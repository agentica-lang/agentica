"""std/actor and std/supervisor: tests/std/actor_test.agc and supervisor_test.agc, whose tests also run in the std
suite (on four schedulers, tests/test_unit_test.py), here on one scheduler.

actor_test covers cast, call, a timed-out call, stop, a handler that ends the actor, a crash, a stop that times out, a
monitor notice, an init that monitors into its own inbox (Actor.inbox), a task the actor spawns that has no inbox, an
actor that calls itself, answers that race the timeout of their call (taken or refused, never lost), a reply to a
caller that ended (cancelled while it waited, returned without its await, or sent a request that another task awaits),
a second reply,
send and await (two actors handling at the same time, an await past its deadline, a second await, a stopped actor, an
await of 0), poll (the answer, a timeout that keeps the request open, 0 or less, poll then await, slices, an actor that
ended), the give-up error after a give_up or a timed out await, give_up (an answer already there, before the answer, as
the answer lands) and the receive timeout (repeated, next to messages, changed per message, 0 or less, a passed
deadline, stop and crash with a wait pending, 1,000 actors with no extra task). The deadline kind is covered under a
flood of messages, before the messages that wait, not moved by messages, a period of 0 or less, dropped when `after_ms`
gives none, the largest period, once a period when quiet, counted from the end of the timeout, a shorter and a longer
period, and a stop with a due deadline. supervisor_test covers a restart that registers the new address,
a child that ends without a crash, a restart that starts the receive timeout again, the stop order, the restart limit
(the supervisor crashes), failed starts (in the register block, in init, many next to another child's crash, many in a
row), the window of the limit, a crashing terminate and a child error that reads like a supervisor reason. The crashes
leave their diagnostics in the tests' output.
"""
import json

import pytest

from tests.agentica_test import TESTS, cli, run, vm_environment

# A test file and how many tests it has.
FILES = [("actor_test.agc", 62), ("supervisor_test.agc", 12)]


@pytest.mark.parametrize("name,count", FILES)
def test_the_actor_and_supervisor_tests_pass_on_one_scheduler(name, count):
    command = cli() + ["test", "--json", str(TESTS / "std" / name)]
    result = run(command, env=vm_environment({"AGENTICA_SCHEDULERS": 1}))
    assert result.stderr == ""
    report = json.loads(result.stdout)
    failed = [(scenario["name"], scenario["error"]) for file in report["files"] for scenario in file["scenarios"]
              if scenario["status"] != "passed"]
    assert (result.code, report["passed"], failed) == (0, count, []), report["files"][0]["error"]


def halt_code(tmp_path, imports, line):
    program = tmp_path / "halt.agc"
    program.write_text(f"{imports}\n\ndef main() -> Void\n{line}\nend\n", encoding="utf-8")
    result = run(cli() + ["--json", str(program)], env=vm_environment())
    assert result.code == 1
    return json.loads(result.stderr.strip().splitlines()[-1])["code"]


def test_start_halts_on_options_out_of_range(tmp_path):
    line = "  _ = Supervisor.start([], Supervisor.Options(within_ms: 0))"
    assert halt_code(tmp_path, 'import Supervisor from "std/supervisor"', line) == "RUNTIME-UNWRAP-ERROR"


def test_inbox_outside_an_actor_halts(tmp_path):
    line = "  inbox: Channel[Int] = Actor.inbox\n  inbox.close"
    assert halt_code(tmp_path, 'import Actor from "std/actor"', line) == "RUNTIME-UNWRAP-ERROR"


def test_actor_cancelled_before_first_turn_gives_actor_gone(tmp_path):
    program = tmp_path / "cancel_first_turn.agc"
    program.write_text(
        'import Actor from "std/actor"\n\n'
        "enum Msg\n"
        "  Get(Actor.Reply[Int])\n"
        "end\n\n"
        "def handle(state: Int, msg: Msg) -> Actor.Step[Int]\n"
        "  case msg\n"
        "    Msg.Get(reply) ->\n"
        "      _ = Actor.reply(reply, state)\n"
        "      Actor.continue(state)\n"
        "  end\n"
        "end\n\n"
        "def main() -> Void\n"
        "  actor = Actor.start(Actor.Behaviour(init: -> { 0 }, handle: &handle))\n"
        "  req = Actor.send(actor.address, ->(reply: Actor.Reply[Int]) { Msg.Get(reply) }).unwrap!\n"
        "  Task.cancel(actor.task)\n"
        "  res = Actor.await(req, 3000)\n"
        "  _ = Task.await(actor.task)\n"
        "  puts(res)\n"
        "end\n",
        encoding="utf-8",
    )
    result = run(cli() + [str(program)], env=vm_environment({"AGENTICA_SCHEDULERS": 1}))
    assert (result.code, result.stderr, result.stdout.strip()) == (0, "", 'error("actor: gone", kind: "actor.gone")')


def test_cancelled_caller_keeps_given_up(tmp_path):
    # Self-cancellation ends the turn. Cancel from another scheduler and require a result from the last turn.
    program = tmp_path / "cancel_given_up.agc"
    program.write_text("""\
import Actor from "std/actor"

def caller(ready: Channel[Bool], results: Channel[Bool]) -> Result[Void]
  inbox: Channel[Actor.Reply[Int]] = Channel.new(1)
  req = try Actor.send(inbox.address, ->(reply: Actor.Reply[Int]) { reply })
  _ = Actor.give_up(req)
  ready.close
  while true
    case ready.recv(0)
      error(e) if e.is_a?("task.cancelled") -> break
      _ -> nil
    end
  end

  polled: Result[Optional[Int]] = error("actor: given up", kind: "actor.given_up")
  expected: Result[Int] = error("actor: given up", kind: "actor.given_up")
  same = Actor.poll(req, 0) == polled and Actor.await(req, 0) == expected and Actor.give_up(req) == expected
  results.send(same, 0)
end

def main() -> Void
  results: Channel[Bool] = Channel.new(1)
  for _ in 1..100
    ready: Channel[Bool] = Channel.new(1)
    t = Task.spawn do caller(ready, results) end
    while !ready.closed?
      next
    end

    Task.cancel(t)
    _ = Task.await(t)
    break if !results.empty?
  end

  puts(results.recv(0))
end
""", encoding="utf-8")
    result = run(cli() + [str(program)], env=vm_environment({"AGENTICA_SCHEDULERS": 4}))
    assert (result.code, result.stderr, result.stdout.strip()) == (0, "", "ok(true)")
