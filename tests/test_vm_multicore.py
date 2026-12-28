"""Programs on several scheduler threads (--schedulers 4).

A run has one scheduler per logical core unless it asks for a count; these cases pin four, so they mean the same on
any machine. The goldens of tests/fixtures/vm are taken at one scheduler (tests/vm_diff_support.py) and must hold at
four too, except where the order of output between tasks is not fixed (the ORDER set), which keeps its golden at
`--schedulers 1`, and the short programs of one task with no I/O but their prints (SHARED_WORK), which show nothing
new there. TCP, TLS, the HTTP server, processes, the child channel and the Test protocol post every step to the I/O
thread, so their fixtures run here. The other cases check what threads must keep: whole lines, exact sums, timers
that fire, the end of the run from any scheduler, standard input and FIFOs, sockets and processes used and closed from
several schedulers, and what still needs one scheduler.
`make test-multicore` runs this module; `make vm-tsan-run` runs it on a ThreadSanitizer build.
"""
import contextlib
import functools
import hashlib
import json
import os
import platform
import re
import signal
import socket
import ssl
import subprocess
import sys
import threading
import time

import pytest

try:
    import fcntl
except ImportError:
    fcntl = None

from tests.agentica_test import (FIFO_FILE_REASON, FIXTURES, NO_CHECK_MODE, PYTHON, TARGET_OS, UNDER_WINE, WINDOWS,
                                 Pid, cli, compile_agc, compile_text, host_only, kill_process, process_alive, require,
                                 run, scaled, tool, vm_binary, vm_command, vm_environment, wait_readable, wait_until,
                                 SKIP_BUILD, SKIP_HARNESS, SKIP_HOST_ONLY, other_binary, skip, skip_if)
from tests import vm_diff_support as diff

SCHEDULERS = os.environ.get("AGENTICA_VM_TEST_SCHEDULER_COUNT", "4")
FLAGS = ["--schedulers", SCHEDULERS]
# A race case runs once in the fast tier and 3 times in the slow tier (make test-slow); the weekly sweep sets
# AGENTICA_RACE_REPEATS=20 for the long soak.
REPEATS = int(os.environ.get("AGENTICA_RACE_REPEATS") or "3")
RACE = pytest.mark.parametrize(
    "repeats", [1, pytest.param(REPEATS, marks=pytest.mark.slow)], ids=["once", "%dx" % REPEATS])
# The two cases that cost 8 s a repetition (170 s at 20x) repeat 3 times in the slow tier: one repetition already runs
# 100 rounds or 10 VM runs, enough to catch the fixed race almost surely. The weekly sweep sets
# AGENTICA_HEAVY_RACE_REPEATS=20 for the long soak.
HEAVY_REPEATS = int(os.environ.get("AGENTICA_HEAVY_RACE_REPEATS") or "3")
HEAVY_RACE = pytest.mark.parametrize(
    "repeats", [1, pytest.param(HEAVY_REPEATS, marks=pytest.mark.slow)], ids=["once", "%dx" % HEAVY_REPEATS])

# The output of these fixtures depends on how tasks interleave (prints from several tasks, a race against a deadline,
# which of two tasks finds an await cycle, whether a task has run after a yield or a preemption, the count of tasks
# still pending), which a run on several threads does not fix. channel-owner-ends counts on a yield (Task.sleep(0))
# letting a task it spawned send first; a spinning scheduler takes that task at once and runs it beside the yielder.
# process-close-crash prints the crashes of two tasks; process-close-cancel, test-assertions and test-crash-observed
# count on Task.sleep(0) letting another task run first (a close that ends before its owner crashes, the tasks of a
# test that crash before it returns). process-channel-close counts on Task.sleep(100) being long enough for its tasks
# to build a 1 MB text and park before the close, which a ThreadSanitizer build is too slow for. process-close-async
# counts on its closer parking in Process.close so that the other task prints first; on another thread the closer's
# kill and exit can end before that task runs. task-pass prints from several tasks in the order that their calls of
# Task.pass give. The cases further down that wait on a line or a task's end instead
# (test_a_crash_cancels_a_task_inside_process_close..., ...channel_calls..., ...observes_task_crashes...) keep that
# coverage at four schedulers.
ORDER = {"channel-fan-in", "channel-owner-ends", "channel-owner-handoff", "channel-returned-order", "handle-spawn-owning",
         "gc-yield", "logger-tasks", "process-channel-close", "process-close-async",
         "process-close-cancel", "process-close-crash",
         "task-await-cycle", "task-crash-descendants", "task-crash-result", "task-pass", "task-pending-count",
         "task-preempt-fail", "task-file-close", "tcp-tasks", "test-assertions", "test-crash-observed", "test-run-task"}


def vm(bytecode, *flags, args=(), stdin=None, env=None, timeout=None):
    extra = env or {}
    options = {} if timeout is None else {"timeout": timeout}
    return run([*vm_command(), *FLAGS, *flags, "--", bytecode, *args], stdin=stdin, env=vm_environment(extra),
               **options)


def program(tmp_path, name, text):
    return compile_text(text, name, tmp_path)


# A fixture whose source names none of these runs one task whose only I/O is its prints (a run with
# AGENTICA_VM_TRACE=sched,io shows one spawn and only output jobs). At four schedulers three of them stay idle, so a
# short such run proves nothing its golden does not, and is left out. A run of SHORT_STEPS steps or more is kept: it
# has several turns, so its task can move between schedulers, and the GC runs with the other schedulers parked. The
# list must grow with the I/O builtins: a new module or Lazy terminal that does I/O goes here. What it leaves out of the
# words that look like work: `import` (a module is one more file of the same task), Path.join (the one Path call that
# does no I/O), Time (the clock and the date types) and the System calls that only read the process (args, env, pid, os,
# hostname, executable); System.exit, System.signal and System.subscribe stay.
SHARED_WORK = re.compile(r"\b(Task|Channel|TCP|TLS|HTTP|HttpWire|Process|Child|File|Dir|Native|FrontEnd|Logger"
                         r"|LogRegistry|Test|KDF|Profile|ATS|extern|compute|gets|write_lines|write_bytes)\b"
                         r"|\bPath\.(?!join\b)|\bSystem\.(exit|signal|subscribe)\b|\bIO\.(gets|read|eof|flush)")
SHORT_STEPS = 5000


def fixture_cases():
    cases = []
    for path in diff.fixture_programs():
        if path.stem in ORDER:
            continue
        if not SHARED_WORK.search(path.read_text(encoding="utf-8")) and diff.read_expected_steps(path) < SHORT_STEPS:
            continue
        cases.append(pytest.param(path, id=path.stem))
    return cases


def golden_outcome(path, tmp_path, flags, env=None):
    """The outcome of the fixture at PATH run as its golden is taken, with FLAGS added; a skip when it has a reason."""
    reason = diff.skip_reason(path.name)
    if reason:
        skip(*reason)
    fixture = diff.Fixture.of(path)
    bytecode = diff.compile_agc(path, tmp_path / (path.stem + ".agcb"))
    return diff.outcome(diff.run_fixture_vm(fixture, bytecode, 0, tmp_path, flags, env))


@functools.cache
def asan_build():
    return b"__asan_init" in vm_binary().read_bytes()


@functools.lru_cache(maxsize=None)
def without_collector():
    """The sanitizer builds (ASan and TSan) have no libgc: nothing is freed and the gc trace has no collections. TSan
    keeps young chunks, ASan does not."""
    binary = vm_binary().read_bytes()
    return b"__asan_init" in binary or b"__tsan_init" in binary


@functools.lru_cache(maxsize=None)
def stress_build():
    """The GC stress build (make vm-gc-stress), which keeps its symbols: a collection every 64 allocations, an
    evacuation at every turn, and every young chunk let go filled with a byte that is no value."""
    return b"agc_gc_stress_step" in vm_binary().read_bytes()


def young_modes():
    """The values of AGENTICA_GC_YOUNG that this binary takes and that differ: an ASan build has no chunks, so `all`
    would run `off` again; Windows has no check mode (chunks that fault once their task let them go)."""
    if asan_build():
        return ("off",)
    return ("off", "all") if WINDOWS else ("off", "all", "check")




# Under ASan the fast and slow tiers leave the replay out: it repeats the one-scheduler goldens of the same binary, and
# make vm-tsan-run runs it under ThreadSanitizer. make vm-sanitize-replay (weekly, sweep.yml) runs it on the ASan
# binary with AGENTICA_ASAN_REPLAY=1, which is what finds heap errors in task migration, wake-ups and worker jobs.
@pytest.mark.parametrize("path", fixture_cases())
def test_a_fixture_keeps_its_golden_on_four_schedulers(path, tmp_path):
    if asan_build() and not os.environ.get("AGENTICA_ASAN_REPLAY"):
        skip(SKIP_BUILD,
             "the golden replay of an ASan build repeats the one-scheduler goldens; TSan and release run it")
    assert golden_outcome(path, tmp_path, FLAGS) == diff.read_expected(path)


# The same replay with every value in young chunks (AGENTICA_GC_YOUNG=all, vm/nursery.c) and a heap that collects
# often, in the slow tier: a chunk that the collector freed while a value in it was still in use would show here.
@pytest.mark.slow
@pytest.mark.parametrize("path", fixture_cases())
def test_a_fixture_keeps_its_golden_on_four_schedulers_with_young_chunks(path, tmp_path):
    if asan_build():
        skip(SKIP_BUILD, "an ASan build has no young chunks")
    young = {"AGENTICA_GC_YOUNG": "all", "AGENTICA_GC_HEAP": "0"}
    assert golden_outcome(path, tmp_path, FLAGS, young) == diff.read_expected(path)


# Tasks on four schedulers build strings, lists, maps and structs in their young chunks, send them to the main task,
# end (which lets their chunks go) or are cancelled in the middle of allocating, while the small heap collects often;
# the main task reads every value after its maker has ended.
YOUNG = """\
struct Item
  name: String
  tags: List[String]
end

def build(k: Int, out: Channel[Map[String, Item]]) -> Int
  items: Map[String, Item] = {}
  for i in 0...10000
    name = "item-#{k}-#{i}"
    items = items.put(name, Item(name: name, tags: name.split("-")))
  end
  out.send(items, 60000).unwrap!
  items.size
end

def spin(_k: Int) -> Int
  total = 0
  while true
    total += "x#{total}".size
  end
  total
end

def main() -> Void
  out: Channel[Map[String, Item]] = Channel.new(8)
  spinners = (1..4).to_a.map { |k| Task.spawn(&spin, k) }
  makers = (1..8).to_a.map { |k| Task.spawn { build(k, out) } }
  sizes = makers.map { |t| Task.await(t) }
  spinners.each { |t| Task.cancel(t) }
  total = 0
  for _ in 0...8
    items = out.recv(60000).unwrap!
    for name in items.keys
      item = items.get(name).unwrap!
      total += item.name.size + item.tags.size
    end
  end
  puts("#{sizes.sum} #{total}")
end
"""


def expected_young():
    names = ["item-%d-%d" % (k, i) for k in range(1, 9) for i in range(10000)]
    return "%d %d\n" % (len(names), sum(len(name) + 3 for name in names))


@pytest.mark.parametrize("mode", ["off", "all", "check"])
def test_values_in_young_chunks_outlive_their_task_and_its_cancel(tmp_path, mode):
    if mode not in young_modes():
        if WINDOWS:
            skip(SKIP_HOST_ONLY, NO_CHECK_MODE)
        skip(SKIP_BUILD, "an ASan build has no young chunks")
    bytecode = program(tmp_path, "young", YOUNG)
    result = vm(bytecode, env={"AGENTICA_GC_YOUNG": mode, "AGENTICA_GC_HEAP": "0"})
    assert (result.code, result.stdout, result.stderr) == (0, expected_young(), "")


# 64 tasks each make about 3 MB of strings, in chunks of up to 1 MiB, then park; main cancels them all but keeps their
# handles. No builtin collects, so main makes garbage before and after the cancel: 1M strings before, and after it
# 20,000 strings too big for a chunk, about 200 MB that libgc's own sizing (AGENTICA_GC_HEAP=0) collects every few
# MB, so its trace shows the heap after the cancel. A window per parked task was 64 MB and more until the cancel.
CANCELLED_YOUNG = """\
def fill(k: Int, ready: Channel[Int], hold: Channel[Int]) -> Int
  total = 0
  for i in 0...60000
    total += "chunk-#{k}-#{i}-padding-padding".size
  end
  ready.send(total, 60000).unwrap!
  hold.recv(600000).unwrap!
end

def main() -> Void
  ready: Channel[Int] = Channel.new(64)
  hold: Channel[Int] = Channel.new(1)
  tasks = (1..64).to_a.map { |k| Task.spawn { fill(k, ready, hold) } }
  for _ in 0...64
    ready.recv(60000).unwrap!
  end
  garbage = 0
  for i in 0...1000000
    garbage += "held-#{i}-padding-padding-padding".size
  end
  tasks.each { |t| Task.cancel(t) }
  for i in 0...20000
    garbage += ("garbage-#{i}-" * 800).size
  end
  puts("#{tasks.size} #{garbage > 0}")
end
"""


def test_a_parked_task_holds_no_young_chunks_before_or_after_a_cancel(tmp_path):
    """A task gives its chunks back when it parks, and all tasks share a budget of 32 MiB while they run; finish_task
    drops what a task that ends still has, a cancelled one too, though the handles keep the tasks."""
    if without_collector():
        skip(SKIP_BUILD, "a sanitizer build has no collector")
    bytecode = program(tmp_path, "cancelled", CANCELLED_YOUNG)
    path = tmp_path / "cancelled.trace"
    result = vm(bytecode, env={"AGENTICA_GC_YOUNG": "all", "AGENTICA_GC_HEAP": "0", "AGENTICA_VM_TRACE": "gc",
                               "AGENTICA_VM_TRACE_FILE": path})
    assert (result.code, result.stdout) == (0, "64 true\n"), result.stderr
    used = [int(n) for n in re.findall(r" gc collect at=\w+ .* used=([0-9]+)", path.read_text(encoding="utf-8"))]
    if not used:
        skip(SKIP_BUILD, "a build without the gc trace (TRACE=0)")
    # At the end: about 1 MB of data and the pool of the scheduler that runs main, 4 MiB that it never clears since it
    # never sleeps. A second scheduler that ran main may still have its pool when the last collection runs, so the
    # bound has room for two; 64 tasks that kept their chunks would hold far more.
    assert max(used) < 64 << 20 and used[-1] < 12 << 20, (max(used), used[-1])


# 32 tasks each make about 1 MB of strings and park on a job (the read of a process that says nothing). main cancels
# them all but keeps their handles, with garbage before and after: strings too big for a chunk after, so the collector
# runs and its trace shows what the cancel freed. Without the cancel, the same tasks still wait at the end.
CANCELLED_ON_A_JOB = """\
def fill(k: Int, ready: Channel[Int]) -> Int
  total = 0
  for i in 0...18000
    total += "chunk-#{k}-#{i}-padding-padding".size
  end
  quiet = Process.spawn("sleep", ["60"]).unwrap!
  ready.send(total, 60000).unwrap!
  case Process.read_line(quiet, 60000)
    ok(_) -> total + 1
    error(_) -> total
  end
end

def main() -> Void
  ready: Channel[Int] = Channel.new(32)
  tasks = (1..32).to_a.map { |k| Task.spawn { fill(k, ready) } }
  for _ in 0...32
    ready.recv(60000).unwrap!
  end
  garbage = 0
  for i in 0...1000000
    garbage += "held-#{i}-padding-padding-padding".size
  end
  tasks.each { |t| Task.cancel(t) }
  for i in 0...20000
    garbage += ("garbage-#{i}-" * 800).size
  end
  puts("#{tasks.size} #{garbage > 0}")
end
"""


@host_only(WINDOWS, "the job is the read of a `sleep` process, a POSIX program")
@pytest.mark.parametrize("cancelled", [True, False], ids=["cancelled", "waiting"])
def test_a_task_parked_on_a_job_lets_its_young_chunks_go(tmp_path, cancelled):
    """finish_task drops the chunks of every task that ends, a cancelled one too: the heap in use falls from the 32
    windows back to almost nothing, though the handles keep the tasks. A task that still waits on its job was
    evacuated at its park and at a collection as any other parked task (its job holds copies): at the last collection
    the heap in use is what the waiting tasks keep alive (4.5 MB on Linux x86-64; 38 MB when a task parked on a job
    kept its window)."""
    if without_collector():
        skip(SKIP_BUILD, "a sanitizer build has no collector")
    text = CANCELLED_ON_A_JOB if cancelled else CANCELLED_ON_A_JOB.replace("  tasks.each { |t| Task.cancel(t) }\n", "")
    assert cancelled or text != CANCELLED_ON_A_JOB
    bytecode = program(tmp_path, "parked-job", text)
    path = tmp_path / "parked-job.trace"
    result = vm(bytecode, env={"AGENTICA_GC_YOUNG": "all", "AGENTICA_GC_HEAP": "0", "AGENTICA_VM_TRACE": "gc",
                               "AGENTICA_VM_TRACE_FILE": path})
    assert (result.code, result.stdout) == (0, "32 true\n"), result.stderr
    used = [int(n) for n in re.findall(r" gc collect at=\w+ .* used=([0-9]+)", path.read_text(encoding="utf-8"))]
    if not used:
        skip(SKIP_BUILD, "a build without the gc trace (TRACE=0)")
    if cancelled:
        assert max(used) > 24 << 20 and used[-1] < 8 << 20, (max(used), used[-1])
    else:
        assert used[-1] < 12 << 20, used[-1]


# Long loops with a small live set (the reviews of #2204 and #2213): a State with a 64-key map carried by a loop, by a
# loop that parks on a channel every round and by List.map over a grid of 300 (a list whose leaves are in a collector
# slab); a short string kept per round of about 640 KB of temporaries, by a loop and by List.map. Without the
# evacuation their live values keep every chunk, and the heap in use grows to hundreds of MB. The last two pass values
# between tasks every round, a kept string and the State itself: without the escape barrier (agc_escape) the receiver
# keeps the sender's chunks, and they grow the same way. `lazy` keeps one string per item of a Lazy run: its state
# is followed by the evacuation (the stepper's `evac` hook), so the run keeps no window. `fanned` gives one list of 6000 strings to 300 tasks that
# hold it while main makes garbage: the list leaves its chunk once, not once for each spawn.
GROWING_LOOPS = {
    "fanned": """\
def hold(kept: List[String], gate: Channel[Int], out: Channel[Int]) -> Void
  gate.recv(60000).unwrap!
  out.send(kept.size, 60000).unwrap!
end

def main() -> Void
  gate: Channel[Int] = Channel.new(300)
  out: Channel[Int] = Channel.new(300)
  warm = 0
  for j in 0...5000
    warm += "warm-#{j}".size
  end
  Task.sleep(1)
  kept = (0...6000).to_a.map { |i| "item-#{i}" }
  tasks = (0...300).to_a.map { |_| Task.spawn { hold(kept, gate, out) } }
  for _ in 0...100
    for j in 0...20000
      warm += "x#{j}".size
    end
  end
  for _ in tasks
    gate.send(1, 60000).unwrap!
  end
  total = 0
  for t in tasks
    Task.await(t)
    total += out.recv(60000).unwrap!
  end
  puts("#{total} #{warm > 0}")
end
""",
    "sent": """\
def produce(ch: Channel[String]) -> Void
  for i in 0...200
    junk = 0
    for j in 0...20000
      junk += "x#{j}".size
    end
    ch.send("keep-#{i}-#{junk}", 60000).unwrap!
  end
end

def main() -> Void
  ch: Channel[String] = Channel.new(1)
  t = Task.spawn { produce(ch) }
  kept: List[String] = []
  for _ in 0...200
    kept = kept.append(ch.recv(60000).unwrap!)
  end
  Task.await(t)
  puts("#{kept.size} #{kept[137]}")
end
""",
    "bounced": """\
struct State
  n: Int
  m: Map[String, Int]
end

def bounce(inbox: Channel[State], out: Channel[State], rounds: Int) -> Void
  for i in 0...rounds
    s = inbox.recv(60000).unwrap!
    out.send(State(n: s.n + 1, m: s.m.put("k#{i % 64}", i)), 60000).unwrap!
  end
end

def main() -> Void
  a: Channel[State] = Channel.new(1)
  b: Channel[State] = Channel.new(1)
  t = Task.spawn { bounce(a, b, 150000) }
  a.send(State(n: 0, m: {}), 60000).unwrap!
  last = State(n: 0, m: {})
  for i in 0...150000
    s = b.recv(60000).unwrap!
    last = State(n: s.n + 1, m: s.m.put("j#{i % 64}", i))
    if i < 149999
      a.send(last, 60000).unwrap!
    end
  end
  Task.await(t)
  puts("#{last.n} #{last.m.size}")
end
""",
    "state": """\
struct State
  n: Int
  m: Map[String, Int]
end

def main() -> Void
  s = State(n: 0, m: {})
  for i in 0...600000
    s = State(n: s.n + 1, m: s.m.put("k#{i % 64}", i))
  end
  puts("#{s.n} #{s.m.size}")
end
""",
    "kept": """\
def main() -> Void
  kept: List[String] = []
  for i in 0...200
    junk = 0
    for j in 0...20000
      junk += "x#{j}".size
    end
    kept = kept.append("keep-#{i}-#{junk}")
  end
  puts("#{kept.size}")
end
""",
    "parked": """\
struct State
  n: Int
  m: Map[String, Int]
end

def produce(ch: Channel[Int], rounds: Int) -> Void
  for i in 0...rounds
    ch.send(i, 60000).unwrap!
  end
end

def main() -> Void
  ch: Channel[Int] = Channel.new(1)
  t = Task.spawn { produce(ch, 300000) }
  s = State(n: 0, m: {})
  for _ in 0...300000
    i = ch.recv(60000).unwrap!
    s = State(n: s.n + 1, m: s.m.put("k#{i % 64}", i))
  end
  Task.await(t)
  puts("#{s.n} #{s.m.size}")
end
""",
    "lazy": """\
def churn(n: Int, k: Int) -> Int
  t = 0
  for i in 0...n
    t += "junk-#{i}-#{k}-padpadpad".size
  end
  t
end

def main() -> Void
  kept = (0...400).lazy.map { |k| "keep-#{k}-#{churn(12000, k)}" }.to_a.unwrap!
  more = 0
  for r in 0...200
    more += churn(5000, r)
  end
  puts("#{kept.size} #{kept[399]} #{more}")
end
""",
    "grid": """\
struct State
  n: Int
  m: Map[String, Int]
end

def main() -> Void
  grid = (0...300).to_a.map { |i| State(n: i, m: {}) }
  for _ in 0...1000
    grid = grid.map { |s| State(n: s.n + 1, m: s.m.put("k#{s.n % 64}", s.n)) }
  end
  puts("#{grid[0].n} #{grid[299].m.size}")
end
""",
    "mapped": """\
def main() -> Void
  kept = (0...200).to_a.map do |i|
    junk = 0
    for j in 0...20000
      junk += "x#{j}".size
    end
    "keep-#{i}-#{junk}"
  end
  sum = kept.reduce(0) do |acc, s|
    (acc * 31 + s.size) % 1000003
  end
  puts("#{kept.size} #{sum} #{kept[137]} #{kept[199]}")
end
""",
}


@pytest.mark.parametrize("name, output", [("state", "600000 64\n"), ("kept", "200\n"), ("parked", "300000 64\n"),
                                          ("grid", "1000 64\n"), ("lazy", "400 keep-399-276890 22228000\n"),
                                          ("mapped", "200 923446 keep-137-108890 keep-199-108890\n"),
                                          ("sent", "200 keep-137-108890\n"), ("bounced", "300000 128\n"),
                                          ("fanned", "1800000 true\n")])
def test_a_long_loop_with_young_chunks_keeps_a_flat_heap(tmp_path, name, output):
    """The heap in use after each collection stays at a few MB from the first collections to the last."""
    if without_collector():
        skip(SKIP_BUILD, "a sanitizer build has no collector")
    bytecode = program(tmp_path, name, GROWING_LOOPS[name])
    path = tmp_path / (name + ".trace")
    # A loop that gets its own chunks back asks the collector for little, so the collections are few (4 for `state`
    # on Linux, hundreds without young chunks) and may be none: `lazy` on macOS arm64 with AGENTICA_JIT=always ends
    # before the first one, so every line of the trace has `used=0`, the heap in use after the last collection. What
    # every traced run has is the size of the heap in its last line, which a loop that keeps its chunks takes past
    # 100 MB (8 MB for `state` here, 25 MB for `grid`); the limit ends such a run too.
    result = vm(bytecode, "--max-heap", "96m", env={"AGENTICA_GC_YOUNG": "all", "AGENTICA_GC_HEAP": "0",
                                                    "AGENTICA_VM_TRACE": "gc", "AGENTICA_VM_TRACE_FILE": path})
    assert (result.code, result.stdout) == (0, output), result.stderr
    lines = re.findall(r" gc collect at=\w+ .* heap=([0-9]+) .* used=([0-9]+)", path.read_text(encoding="utf-8"))
    if not lines:
        skip(SKIP_BUILD, "a build without the gc trace (TRACE=0)")
    assert int(lines[-1][0]) < 48 << 20, lines[-1]
    used = [int(n) for _, n in lines if int(n)]
    half = len(used) // 2
    # One collection may find chunks of up to 1 MiB each that a stale word still points into, so a single peak is some
    # MB over the rest: `sent` with AGENTICA_JIT=always peaks between 3 and 9 MB over 30 runs on x86-64 and reached
    # 14 MB once on arm64, with no growth over 5 times the rounds.
    assert not used or (max(used) < 32 << 20 and max(used[half:]) <= max(used[:half] or used) + (16 << 20)), used


# A task that an evacuation at the start of a turn left with the rest of a pointer-free chunk of 1 MiB, of which it
# then uses little before it waits: the whole chunk stays while its rest is the window, so the park gives it back.
# 200 of them held 204 MB.
REST_KEPT = """\
def idler(ch: Channel[Int], k: Int) -> Int
  t = 0
  for i in 0...300
    t += "warm-#{i}-#{k}-padpadpadpadpad".size
  end
  Task.sleep(0)
  src = "abcdefghijklmnopqrstuv," * 60000
  t += src.split(",").size
  src = ""
  Task.sleep(0)
  case ch.recv(600000)
    ok(v) -> t + v
    error(_) -> t
  end
end

def main() -> Void
  ch: Channel[Int] = Channel.new()
  ids: List[Task[Int]] = []
  for k in 0...200
    ids = ids.push(Task.spawn { idler(ch, k) })
    Task.sleep(2)
  end
  garbage = 0
  for i in 0...1000000
    garbage += "garbage-#{i}-padpadpadpadpadpad".size
  end
  ch.close()
  total = 0
  for t in ids
    total += Task.await(t)
  end
  puts("#{total} #{garbage > 0}")
end
"""


def test_a_parked_task_gives_back_the_chunk_whose_rest_was_its_window(tmp_path):
    if without_collector():
        skip(SKIP_BUILD, "a sanitizer build has no collector")
    bytecode = program(tmp_path, "rest", REST_KEPT)
    result = vm(bytecode, "--max-heap", "128m", env={"AGENTICA_GC_YOUNG": "all"})
    assert (result.code, result.stdout) == (0, "13625200 true\n"), result.stderr


# Makes 3 million strings and keeps none.
CHURNS_YOUNG = """\
def main() -> Void
  t = 0
  for i in 0...3000000
    t += "item-#{i}-padding-text".size
  end
  puts(t)
end
"""


def collections(tmp_path, bytecode, mode):
    """The output of a run and the lines of its gc trace: how many collections, how many evacuations; None for both
    in a build without the trace (TRACE=0), which writes no line."""
    path = tmp_path / ("%s.trace" % mode)
    result = vm(bytecode, env={"AGENTICA_GC_YOUNG": mode, "AGENTICA_VM_TRACE": "gc", "AGENTICA_VM_TRACE_FILE": path})
    trace = path.read_text(encoding="utf-8") if path.exists() else ""
    if " gc alloc sched=" not in trace:
        return result, None, None
    return result, len(re.findall(r" gc collect ", trace)), len(re.findall(r" gc evacuate ", trace))


def test_young_chunks_are_on_by_default_and_can_be_disabled(tmp_path):
    """Observe nursery evacuations through the CLI GC trace."""
    bytecode = program(tmp_path, "young-default", CHURNS_YOUNG)
    default_on = not without_collector() and not asan_build()
    for mode, expected in ((None, default_on), ("", default_on), ("off", False)):
        result, _, evacuations = collections(tmp_path, bytecode, mode)
        assert (result.code, result.stdout, result.stderr) == (0, "73888890\n", "")
        if evacuations is None:
            skip(SKIP_BUILD, "a build without the gc allocation trace")
        assert bool(evacuations) == expected, mode


def test_a_task_takes_again_the_chunks_it_let_go(tmp_path):
    """The chunks of a window go to the scheduler's pool and are the next ones taken, so the collector is asked for a
    few chunks, not for one per window: it collects far less often than without young chunks."""
    if "all" not in young_modes() or without_collector() or stress_build():
        skip(SKIP_BUILD, "needs young chunks and a collector that collects when the heap asks")
    bytecode = program(tmp_path, "churns", CHURNS_YOUNG)
    counts = {}
    for mode in ("off", "all"):
        result, counts[mode], _ = collections(tmp_path, bytecode, mode)
        assert (result.code, result.stdout, result.stderr) == (0, "73888890\n", "")
    if counts["off"] is None:
        skip(SKIP_BUILD, "a build without the gc trace (TRACE=0)")
    assert counts["off"] and counts["all"] * 3 <= counts["off"], counts


# A program with module constants: its entry sets them and hands over to main.
CONSTANTS_YOUNG = """\
NAMES = ["a", "b", "c"]

def main() -> Void
  t = 0
  for i in 0...200000
    t += "item-#{i}-#{NAMES[i % 3]}".size
  end
  puts(t)
end
"""


def test_main_takes_chunks_in_a_program_with_module_constants(tmp_path):
    """Only the entry that sets the Globals table runs without chunks (run_task in vm/task.c), not main after it."""
    if "all" not in young_modes():
        skip(SKIP_BUILD, "an ASan build has no young chunks")
    bytecode = program(tmp_path, "constants", CONSTANTS_YOUNG)
    result, collected, evacuated = collections(tmp_path, bytecode, "all")
    assert (result.code, result.stdout, result.stderr) == (0, "2488890\n", "")
    if evacuated is None:
        skip(SKIP_BUILD, "a build without the gc trace (TRACE=0)")
    assert evacuated >= 5, (collected, evacuated)


# Eight tasks that churn while main keeps 300,000 strings, about 30 MB: every scheduler has chunks in its pool, which
# no collection frees. With pools that kept theirs the run needed 80 MB; it passes with 56 MB, and fails with 48.
POOLS_UNDER_A_LIMIT = """\
struct Pair
  a: String
  b: Int
end

def churn(k: Int, rounds: Int) -> Int
  t = 0
  for i in 0...rounds
    p = Pair(a: "junk-#{i}-#{k}-padpadpad", b: i)
    t += p.a.size + p.b % 3
  end
  t
end

def main() -> Void
  ws = (0...8).to_a.map { |k| Task.spawn { churn(k, 400000) } }
  kept: List[String] = []
  for i in 0...300000
    kept = kept.push("kept-#{i}-" + ("p" * 40))
    if i % 1000 == 0
      Task.sleep(0)
    end
  end
  total = 0
  for t in ws
    total += Task.await(t)
  end
  puts("#{kept.size} #{total}")
end
"""


def test_the_pools_of_young_chunks_go_when_the_heap_is_near_its_limit(tmp_path):
    if "all" not in young_modes() or without_collector():
        skip(SKIP_BUILD, "needs young chunks and the collector")
    if stress_build():
        skip(SKIP_BUILD, "the GC stress build evacuates at every turn and needs another limit")
    # Measured at four schedulers on Linux x86-64: 64 MB is 8 MB over what the run needs there, and under the 80 MB
    # that pools which kept their chunks needed. How libgc grows its heap differs elsewhere, so the other systems get
    # more room and only show that the run ends.
    measured = TARGET_OS.startswith("linux") and platform.machine() in ("x86_64", "AMD64")
    bytecode = program(tmp_path, "pools", POOLS_UNDER_A_LIMIT)
    result = run([*vm_command(), "--schedulers", "4", "--max-heap", "64m" if measured else "96m", "--", bytecode],
                 env=vm_environment({"AGENTICA_GC_YOUNG": "all"}), timeout=scaled(300))
    assert (result.code, result.stdout) == (0, "300000 75911112\n"), result.stderr


# Eight tasks each send 3000 young lines to a process that reads nothing for 200 ms, so a send waits on a full pipe,
# then wait for the line it answers, while eight more churn on the same schedulers and take the chunks that are let
# go. The test is for the GC stress build, where every turn that bumped evacuates and every chunk let go is filled,
# so a line or a note that went to a pool while something still read it gives another checksum, another sum or a
# fault. These builtins give their jobs copies (start_job escapes the context), and so does every kind:
# test_a_job_reads_no_young_chunk_of_its_parked_task checks that in the check mode.
HELD_BY_A_JOB = """\
struct Note
  name: String
  n: Int
end

def holder(k: Int) -> Int
  child = Process.spawn("sh", ["-c", "sleep 0.2; cksum"]).unwrap!
  sum = 0
  for i in 0...3000
    note = Note(name: "note-#{k}-#{i}-padding-padding-padding\\n", n: i)
    Process.send(child, note.name, 60000).unwrap!
    sum += note.name.size + note.n
  end
  Process.close_stdin(child, 60000).unwrap!
  line = Process.read_line(child, 60000).unwrap!
  sum + line.split(" ")[0].to_i! % 1000
end

def churn(k: Int) -> Int
  t = 0
  for _ in 0...20
    for i in 0...300
      t += Note(name: "junk-#{k}-#{i}", n: i).name.size
    end
    Task.sleep(0)
  end
  t
end

def main() -> Void
  held = (0...8).to_a.map { |k| Task.spawn { holder(k) } }
  busy = (0...8).to_a.map { |k| Task.spawn { churn(k) } }
  a = held.map { |t| Task.await(t) }.sum
  b = busy.map { |t| Task.await(t) }.sum
  puts("#{a} #{b}")
end
"""


@host_only(WINDOWS, "the job is the read of a `sh` process, a POSIX program")
def test_tasks_that_wait_on_a_job_keep_their_values_while_others_take_chunks(tmp_path):
    """Runs on every build; the GC stress build is the one that shows a chunk taken too early, and make vm-gc-stress
    sets a mark so that its step fails on any other binary."""
    assert stress_build() or not os.environ.get("AGENTICA_EXPECT_GC_STRESS"), "not a GC stress build"
    bytecode = program(tmp_path, "held", HELD_BY_A_JOB)
    result = vm(bytecode, env={"AGENTICA_GC_YOUNG": "all"}, timeout=scaled(300))
    assert (result.code, result.stdout, result.stderr) == (0, "36847644 462400\n", "")


# A task parked on a job is evacuated, and lets its young chunks go, while its job still runs: a pool thread does the
# work, the I/O thread starts the wait and fills the result, and the task's next turn runs `done` or `expired` on the
# job's data after the evacuation at the start of that turn. So a job that kept a pointer into the chunks of its task
# (a path, a host, a line to send, a process argument made there) would read memory that was let go, which faults in
# the check mode. Tasks with young chunks wait on a job of each kind with such arguments, while another task makes the
# collector run: a TCP send on a full socket and a read that nothing answers (one across several collections), a
# file write and append with a deadline of 1 ms, a process that reads its input late and one that says nothing, a DNS
# lookup, a TLS context with a CA path and ALPN names, PBKDF2, an RSA key, reads of standard input from a pipe, and an
# HTTP server whose keep-alive connections wait for their next request or their idle timeout. Deadlines fire after
# the park evacuated the task, and main cancels one task of each kind while it waits (docs/vm/05, §5.3).
IO_JOBS = """\
import HTTP from "std/http"

def churn(k: Int, n: Int) -> Int
  t = 0
  for i in 0...n
    t += "churn-#{k}-#{i}-padding".size
  end
  t
end

def garbage(rounds: Int) -> Int
  t = 0
  for r in 0...rounds
    for i in 0...200
      t += ("garbage-#{r}-#{i}-" * 400).size
    end
    Task.sleep(1)
  end
  t
end

def wait_ms(i: Int) -> Int
  if i % 3 == 0
    return 10
  end
  5000
end

def drain(socket: TCP.Socket) -> Int
  got = 0
  last = -1
  while got > last
    last = got
    Task.sleep(20)
    case TCP.recv_bytes(socket, 262144, 5000)
      ok(b) -> got += b.size
      error(_) -> last = got
    end
  end
  got
end

def tcp_send(port: Int, k: Int, parked: Channel[Int]) -> Int
  socket = TCP.connect("127.0.0.1", port, 5000).unwrap!
  sent = 0
  for i in 0...8000
    if i % 500 == 0
      _ = churn(k, 3000)
    end
    if i == 4000
      parked.send(k, 60000).unwrap!
    end
    _ = TCP.send(socket, "line-#{k}-#{i}-" * 150, wait_ms(i % 100))
    sent += 1
  end
  TCP.close(socket)
  sent
end

def tcp_read(port: Int, k: Int, parked: Channel[Int]) -> Int
  socket = TCP.connect("127.0.0.1", port, 5000).unwrap!
  timeouts = 0
  for i in 0...6
    _ = churn(k, 3000)
    if i == 3
      parked.send(k, 60000).unwrap!
    end
    wait = 20
    if i == 4
      wait = 300
    end
    if not Result.ok?(TCP.read_line(socket, wait))
      timeouts += 1
    end
  end
  TCP.close(socket)
  timeouts
end

def file_write(dir: String, k: Int, parked: Channel[Int]) -> Int
  done = 0
  for i in 0...6
    _ = churn(k, 3000)
    if i == 3
      parked.send(k, 60000).unwrap!
    end
    path = Path.join([dir, "f-#{k}-#{i}.txt"]).unwrap!
    _ = File.write_text(path, "text-#{k}-#{i}\\n" * 100, 1)
    file = File.open(path, "append").unwrap!
    for j in 0...20
      _ = File.write(file, "row-#{k}-#{i}-#{j}\\n", 1)
    end
    _ = File.close(file)
    done += 1
  end
  done
end

def process_send(k: Int, parked: Channel[Int]) -> Int
  slow = Process.spawn("sh", ["-c", "sleep 0.2; exec cat >/dev/null"]).unwrap!
  quiet = Process.spawn("sleep", ["6" + "0"]).unwrap!
  _ = Process.send(slow, "p" * 200000, 5000)
  done = 0
  for i in 0...6
    _ = churn(k, 3000)
    if i == 3
      parked.send(k, 60000).unwrap!
    end
    _ = Process.send(slow, "line-#{k}-#{i}-" * 150 + "\\n", wait_ms(i))
    _ = Process.read_line(quiet, 20)
    done += 1
  end
  Process.close(quiet)
  Process.close(slow)
  done
end

def lookups(k: Int, parked: Channel[Int]) -> Int
  done = 0
  for i in 0...6
    _ = churn(k, 3000)
    if i == 3
      parked.send(k, 60000).unwrap!
    end
    _ = DNS.lookup("local" + "host", 1 + i % 2)
    done += 1
  end
  done
end

def secrets(tls: String, k: Int, parked: Channel[Int]) -> Int
  done = 0
  for i in 0...3
    _ = churn(k, 3000)
    if i == 1
      parked.send(k, 60000).unwrap!
    end
    _ = OpenSSL.KDF.pbkdf2_hmac_sha256("secret-#{k}-#{i}".bytes, "salt-#{k}-#{i}".bytes, 20000, 32)
    ca = Path.join([tls, "c" + "a.pem"]).unwrap!
    _ = TLS.client_context(TLS.ClientOptions(ca_file: ca, alpn: ["proto-#{k}", "h-#{i}"]))
    done += 1
  end
  _ = OpenSSL.PKey.generate_key("R" + "SA", 2048)
  done
end

def stdin_lines(k: Int, parked: Channel[Int]) -> Int
  _ = churn(k, 3000)
  parked.send(k, 60000).unwrap!
  lines = 0
  while Result.ok?(IO.gets())
    lines += 1
    _ = churn(k, 300)
  end
  lines
end

def handle(request: HTTP.Request) -> Result[HTTP.Response]
  _ = churn(7, 200)
  ok(HTTP.Response(status: 200, headers: [], body: "hello #{request.path}\\n".bytes))
end

def http_client(base: String, k: Int) -> Int
  conn = HTTP.start(base).unwrap!
  served = 0
  for i in 0...20
    _ = churn(k, 1000)
    head = HTTP.send_request(conn, "GET", "/p-#{k}-#{i}", "".bytes).unwrap!
    while HTTP.read_body(conn).unwrap!.size > 0
    end
    if head.status == 200
      served += 1
    end
    Task.sleep(3)
  end
  HTTP.finish(conn)
  served
end

def http_idle(base: String, k: Int) -> Int
  conn = HTTP.start(base).unwrap!
  _ = HTTP.send_request(conn, "GET", "/idle-#{k}", "".bytes).unwrap!
  while HTTP.read_body(conn).unwrap!.size > 0
  end
  Task.sleep(400)
  again = HTTP.send_request(conn, "GET", "/again-#{k}", "".bytes)
  HTTP.finish(conn)
  if Result.ok?(again)
    return 0
  end
  1
end

def main() -> Void
  dir = System.args()[0]
  noise = Task.spawn { garbage(400) }
  sinks = TCP.listen("127.0.0.1", 0).unwrap!
  silent = TCP.listen("127.0.0.1", 0).unwrap!
  parked: Channel[Int] = Channel.new(64)
  senders = (0...4).to_a.map { |k| Task.spawn { tcp_send(TCP.local_port(sinks), k, parked) } }
  readers = (0...4).to_a.map { |k| Task.spawn { tcp_read(TCP.local_port(silent), 10 + k, parked) } }
  drains = (0...4).to_a.map { |_| TCP.accept(sinks, 5000).unwrap! }.map { |s| Task.spawn { drain(s) } }
  accepted = (0...4).to_a.map { |_| TCP.accept(silent, 5000).unwrap! }
  writers = (0...4).to_a.map { |k| Task.spawn { file_write(dir, 20 + k, parked) } }
  children = (0...4).to_a.map { |k| Task.spawn { process_send(30 + k, parked) } }
  dns = (0...4).to_a.map { |k| Task.spawn { lookups(40 + k, parked) } }
  crypto = (0...4).to_a.map { |k| Task.spawn { secrets(System.args()[1], 70 + k, parked) } }
  input = Task.spawn { stdin_lines(80, parked) }
  for _ in 0...25
    parked.recv(60000).unwrap!
  end
  Task.sleep(5)
  [senders, readers, writers, children, dns, crypto].each { |ts| Task.cancel(ts[0]) }
  puts("tcp send #{senders.drop(1).map { |t| Task.await(t) }}")
  puts("tcp read #{readers.drop(1).map { |t| Task.await(t) }}")
  puts("files #{writers.drop(1).map { |t| Task.await(t) }}")
  puts("process #{children.drop(1).map { |t| Task.await(t) }}")
  puts("dns #{dns.drop(1).map { |t| Task.await(t) }}")
  puts("crypto #{crypto.drop(1).map { |t| Task.await(t) }}")
  puts("stdin #{Task.await(input)}")
  accepted.each { |s| TCP.close(s) }
  puts("drained #{drains.map { |t| Task.await(t) > 0 }}")
  server = HTTP.serve("127.0.0.1", 0, HTTP.app(&handle)).unwrap!
  brief = HTTP.serve("127.0.0.1", 0, HTTP.app(&handle), HTTP.ServerOptions(idle_timeout_ms: 50)).unwrap!
  clients = (0...8).to_a.map { |k| Task.spawn { http_client("http://127.0.0.1:#{HTTP.local_port(server)}", 50 + k) } }
  idle = (0...4).to_a.map { |k| Task.spawn { http_idle("http://127.0.0.1:#{HTTP.local_port(brief)}", 60 + k) } }
  puts("http #{clients.map { |t| Task.await(t) }}")
  puts("http idle closed #{idle.map { |t| Task.await(t) }}")
  HTTP.shutdown(brief, 1000)
  HTTP.shutdown(server, 1000)
  puts(Task.await(noise) > 0)
end
"""
IO_JOBS_OUT = """\
tcp send [8000, 8000, 8000]
tcp read [6, 6, 6]
files [6, 6, 6]
process [6, 6, 6]
dns [6, 6, 6]
crypto [3, 3, 3]
stdin 300
drained [true, true, true, true]
http [20, 20, 20, 20, 20, 20, 20, 20]
http idle closed [1, 1, 1, 1]
true
"""


@host_only(WINDOWS, "the jobs include `sh` and `sleep` processes, POSIX programs")
@pytest.mark.parametrize("schedulers", ["1", "4"])
def test_a_job_reads_no_young_chunk_of_its_parked_task(tmp_path, schedulers):
    if "check" not in young_modes():
        skip(SKIP_BUILD, "an ASan build has no young chunks")
    bytecode = program(tmp_path, "io-jobs", IO_JOBS)
    files = tmp_path / "files"
    files.mkdir()
    lines = "".join("input line %d\n" % k for k in range(300))
    result = run([*vm_command(), "--schedulers", schedulers, "--", bytecode, str(files), str(FIXTURES / "tls")],
                 stdin=lines, env=vm_environment({"AGENTICA_GC_YOUNG": "check", "AGENTICA_GC_HEAP": "0"}),
                 timeout=scaled(120))
    assert (result.code, result.stdout, result.stderr) == (0, IO_JOBS_OUT, "")


# 2000 tasks that each hold two chunks while they wait: 1000 strings so the task takes chunks from its next turn (32 KB
# made, YOUNG_EARLY), a turn boundary, then 100 strings in chunks, under the mark of a park (64 KiB), so the park keeps
# them. main closes the channel once every task has said it is there. In the check mode a chunk is a mapping of 64 KiB
# outside the collector's heap: 256 MB of them, which --max-heap counts as it counts the heap. Not for a GC stress
# binary, where every park evacuates.
MAPPED = """\
def idler(ch: Channel[Int], ready: Channel[Int], k: Int) -> Int
  t = 0
  for i in 0...1000
    t += "junk-#{i}-#{k}-padpadpad".size
  end
  Task.sleep(0)
  for i in 0...100
    t += "more-#{i}-#{k}-padpadpad".size
  end
  ready.send(k, 60000).unwrap!
  case ch.recv(600000)
    ok(v) -> t + v
    error(_) -> t
  end
end

def main() -> Void
  ch: Channel[Int] = Channel.new()
  ready: Channel[Int] = Channel.new(2000)
  ids = (0...2000).to_a.map { |k| Task.spawn { idler(ch, ready, k) } }
  for _ in 0...2000
    ready.recv(60000).unwrap!
  end
  ch.close()
  total = 0
  for t in ids
    total += Task.await(t)
  end
  puts(total)
end
"""


# The same tasks, and then main makes 40,000 strings too big for a chunk, so the collector runs while they wait. Each
# holds two chunks under the marks of a park, 115 MB together, which stayed until the tasks ran again.
PARKED_AT_A_COLLECTION = MAPPED.replace("  ch.close()\n", """\
  garbage = 0
  for i in 0...40000
    garbage += ("garbage-#{i}-" * 800).size
  end
  ch.close()
""").replace("  puts(total)\n", "  puts(total + garbage % 7)\n")


def test_a_collection_takes_the_chunks_of_the_tasks_that_are_parked(tmp_path):
    """The scheduler that first sees that a collection ran evacuates every task parked with chunks (young_sweep in
    vm/task.c), so the heap in use falls back to the live data while the tasks still wait."""
    if "all" not in young_modes() or without_collector() or stress_build():
        skip(SKIP_BUILD, "needs young chunks and the collector; in the GC stress build every park evacuates")
    bytecode = program(tmp_path, "parked-collection", PARKED_AT_A_COLLECTION)
    path = tmp_path / "parked-collection.trace"
    result = vm(bytecode, env={"AGENTICA_GC_YOUNG": "all", "AGENTICA_GC_HEAP": "0", "AGENTICA_VM_TRACE": "gc",
                               "AGENTICA_VM_TRACE_FILE": path}, timeout=scaled(300))
    assert (result.code, result.stdout, result.stderr) == (0, "48939005\n", "")
    if "check" in young_modes():
        checked = vm(bytecode, env={"AGENTICA_GC_YOUNG": "check"}, timeout=scaled(300))
        assert (checked.code, checked.stdout, checked.stderr) == (0, "48939005\n", "")
    used = [int(n) for n in re.findall(r" gc collect at=\w+ .* used=([0-9]+)", path.read_text(encoding="utf-8"))]
    if not used:
        skip(SKIP_BUILD, "a build without the gc trace (TRACE=0)")
    # 9 MB at the end here, 115 MB before the sweep existed.
    assert used[-1] < 32 << 20, (max(used), used[-1])
    # With the growth from the live data on, the chunks in use do not count as live: a heap of 88 MB at the end, 224 MB
    # when they did. The bound is between the two, with room for a platform whose heap grows in larger steps.
    sized = vm(bytecode, env={"AGENTICA_GC_YOUNG": "all", "AGENTICA_VM_TRACE": "gc", "AGENTICA_VM_TRACE_FILE": path},
               timeout=scaled(300))
    assert (sized.code, sized.stdout, sized.stderr) == (0, "48939005\n", "")
    heap = [int(n) for n in re.findall(r" gc collect at=\w+ .* heap=([0-9]+)", path.read_text(encoding="utf-8"))]
    assert heap and heap[-1] < 160 << 20, heap[-1:]


# Tasks deep in a recursion wait on a channel with a timeout of 1 ms while others make the collector run. The
# clock of such a wait starts when the task's scheduler next settles its timers; a sweep that held the task in PARKING
# just then lost the deadline, and the task waited for ever.
SWEPT_TIMEOUTS = """\
def bottom(dead: Channel[Int], k: Int, round: Int) -> Int
  t = 0
  for i in 0...800
    t += "w-#{i}-#{k}-#{round}-padpadpad".size
  end
  case dead.recv(1)
    ok(v) -> t + v
    error(_) -> t + 1
  end
end

def deep(dead: Channel[Int], n: Int, k: Int, round: Int) -> Int
  if n == 0
    bottom(dead, k, round)
  else
    deep(dead, n - 1, k, round) + 1
  end
end

def waiter(dead: Channel[Int], k: Int) -> Int
  t = 0
  for round in 0...ROUNDS
    t += deep(dead, 3000, k, round)
  end
  t
end

def churn(n: Int) -> Int
  g = 0
  for i in 0...n
    g += ("garbage-#{i}-" * 800).size
  end
  g
end

def main() -> Void
  dead: Channel[Int] = Channel.new()
  ws = (0...32).to_a.map { |k| Task.spawn { waiter(dead, k) } }
  cs = (0...4).to_a.map { |_k| Task.spawn { churn(CHURN) } }
  total = 0
  for t in ws
    total += Task.await(t)
  end
  for c in cs
    total += Task.await(c) % 7
  end
  puts(total > 0)
end
"""

# Rounds of 200 tasks that wait deep in a recursion on a channel with a long timeout: ten get a value, all are
# cancelled, while three tasks make the collector run. The cancel meets tasks that the sweep holds.
SWEPT_CANCELS = """\
def bottom(ch: Channel[Int], k: Int) -> Int
  t = 0
  for i in 0...800
    t += "w-#{i}-#{k}-padpadpad".size
  end
  case ch.recv(600000)
    ok(v) -> t + v
    error(_) -> t
  end
end

def deep(ch: Channel[Int], n: Int, k: Int) -> Int
  if n == 0
    bottom(ch, k)
  else
    deep(ch, n - 1, k) + 1
  end
end

def waiter(ch: Channel[Int], k: Int) -> Result[Int]
  ok(deep(ch, 200 + k * 5, k))
end

def churn(n: Int) -> Int
  g = 0
  for i in 0...n
    g += ("garbage-#{i}-" * 800).size
  end
  g
end

def main() -> Void
  ch: Channel[Int] = Channel.new()
  cs = (0...3).to_a.map { |_k| Task.spawn { churn(CHURN) } }
  done = 0
  for _ in 0...ROUNDS
    ws = (0...200).to_a.map { |k| Task.spawn { waiter(ch, k) } }
    Task.sleep(5)
    for i in 0...10
      ch.send(i, 1000).unwrap!
    end
    for t in ws
      Task.cancel(t)
    end
    for t in ws
      case Task.await(t)
        ok(_) -> done += 1
        error(_) -> done += 0
      end
    end
  end
  for c in cs
    done += Task.await(c) % 7
  end
  puts(done > 0)
end
"""


SWEPT = {"timeouts": (SWEPT_TIMEOUTS, 100, 60000), "cancels": (SWEPT_CANCELS, 25, 40000)}


@pytest.mark.parametrize("name", sorted(SWEPT))
def test_tasks_that_a_sweep_holds_keep_their_timeouts_and_their_cancels(tmp_path, name):
    """A timeout or a cancel that meets a task while the sweep after a collection holds it (young_sweep in vm/task.c)
    is not lost: the run ends, on four and on eight schedulers."""
    if "all" not in young_modes() or without_collector():
        skip(SKIP_BUILD, "needs young chunks and the collector")
    source, rounds, churn = SWEPT[name]
    text = source.replace("ROUNDS", str(rounds)).replace("CHURN", str(churn))
    bytecode = program(tmp_path, f"swept-{name}", text)
    for schedulers in ("4", "8"):
        result = run([*vm_command(), "--schedulers", schedulers, "--", bytecode],
                     env=vm_environment({"AGENTICA_GC_YOUNG": "all"}), timeout=scaled(120))
        assert (result.code, result.stdout, result.stderr) == (0, "true\n", ""), schedulers


# Parked waiters with young chunks sit in young_parked while a ping-pong pair runs beside string churn that triggers
# collections: a task woken into runnext before a sweep is handed to the global queue so an idle scheduler can take it.
RUNNEXT_BEFORE_SWEEP = """\
def waiter(dead: Channel[Int], k: Int) -> Int
  xs: List[String] = []
  for i in 0...300
    xs = xs.push("w-#{i}-#{k}-pad")
  end
  case dead.recv(60000)
    ok(v) -> v + xs.size
    error(_) -> xs.size
  end
end

def main() -> Void
  dead: Channel[Int] = Channel.new()
  waiters = (0...120).to_a.map { |k| Task.spawn { waiter(dead, k) } }
  ping: Channel[Int] = Channel.new()
  pong: Channel[Int] = Channel.new()
  responder = Task.spawn do
    while true
      case ping.recv(10000)
        ok(v) ->
          if v < 0
            break
          end
          _ = pong.send(v, 10000)
        error(_) -> break
      end
    end
  end
  total = 0
  g = 0
  for round in 0...300
    _ = ping.send(round, 10000)
    g += ("c-#{round}-" * 3000).size
    case pong.recv(10000)
      ok(v) -> total += v
      error(_) -> nil
    end
  end
  _ = ping.send(-1, 10000)
  dead.close()
  for w in waiters
    _ = Task.await(w)
  end
  Task.await(responder)
  puts("#{total}:#{g % 7}")
end
"""


@pytest.mark.parametrize("mode", young_modes())
def test_runnext_handed_to_queue_before_young_sweep(tmp_path, mode):
    """Smoke run under young_modes(), no timing bound: young_sweep beside a ping-pong pair; `off` is the baseline."""
    bytecode = program(tmp_path, "runnext-sweep", RUNNEXT_BEFORE_SWEEP)
    result = run([*vm_command(), "--schedulers", "4", "--", bytecode],
                 env=vm_environment({"AGENTICA_GC_YOUNG": mode}), timeout=scaled(120))
    assert (result.code, result.stdout, result.stderr) == (0, "44850:5\n", ""), mode


def test_the_mappings_of_the_check_mode_count_against_the_heap_limit(tmp_path):
    if "check" not in young_modes():
        if WINDOWS:
            skip(SKIP_HOST_ONLY, NO_CHECK_MODE)
        skip(SKIP_BUILD, "an ASan build has no young chunks")
    if without_collector():
        skip(SKIP_BUILD, "a sanitizer build has no collector")
    bytecode = program(tmp_path, "mapped", MAPPED)
    roomy = vm(bytecode, "--max-heap", "1g", env={"AGENTICA_GC_YOUNG": "check"})
    assert (roomy.code, roomy.stdout, roomy.stderr) == (0, "48939000\n", "")
    tight = vm(bytecode, "--max-heap", "64m", env={"AGENTICA_GC_YOUNG": "check"})
    assert (tight.code, tight.stdout) == (70, "") and "RUNTIME-HEAP-LIMIT" in tight.stderr, tight.stderr


# Tasks that each make about 1 MB of strings, in turns, and then wait on a channel. A window per task would be 600 MB
# for 300 of them: a task gives its chunks back when it parks, and at the end of a turn when it holds its share while
# the chunks of the tasks that can run are over their budget (vm/nursery.c).
WAITING_TASKS = """\
def worker(ch: Channel[Int], k: Int) -> Int
  t = 0
  for i in 0...2000
    t += "junk-#{i}-#{k}-padpadpad".size
  end
  Task.sleep(0)
  for i in 0...8000
    t += "more-#{i}-#{k}-padpadpad".size
  end
  case ch.recv(600000)
    ok(v) -> t + v
    error(_) -> t
  end
end

def main() -> Void
  count = System.args()[0].to_i!
  ch: Channel[Int] = Channel.new()
  tasks = (0...count).to_a.map { |k| Task.spawn { worker(ch, k) } }
  Task.sleep(300)
  for k in 0...count
    _ = ch.send(k, 60000)
  end
  total = 0
  for t in tasks
    total += Task.await(t)
  end
  puts(total)
end
"""


@pytest.mark.parametrize("count, total", [(300, "67278850"), pytest.param(3000, "706738500", marks=pytest.mark.slow)])
def test_many_tasks_with_young_chunks_hold_a_budget_and_not_a_window_each(tmp_path, count, total):
    if without_collector():
        skip(SKIP_BUILD, "a sanitizer build has no collector")
    bytecode = program(tmp_path, "waiting", WAITING_TASKS)
    path = tmp_path / "waiting.trace"
    result = vm(bytecode, "--max-heap", "128m", args=[str(count)], timeout=scaled(300),
                env={"AGENTICA_GC_YOUNG": "all", "AGENTICA_VM_TRACE": "gc", "AGENTICA_VM_TRACE_FILE": path})
    assert (result.code, result.stdout) == (0, total + "\n"), result.stderr
    if count == 300 and "check" in young_modes():
        checked = vm(bytecode, args=["300"], timeout=scaled(300), env={"AGENTICA_GC_YOUNG": "check"})
        assert (checked.code, checked.stdout, checked.stderr) == (0, total + "\n", "")
    used = [int(n) for n in re.findall(r" gc collect at=\w+ .* used=([0-9]+)", path.read_text(encoding="utf-8"))]
    if not used:
        skip(SKIP_BUILD, "a build without the gc trace (TRACE=0)")
    # 34 MB with 300 tasks and 41 MB with 3000, against 20 MB without chunks; a window per task is 560 MB and 3.9 GB.
    assert max(used) < 96 << 20, max(used)


# Loops that print, crash a task or map a list every round. In the check mode a window that anything outside the
# frames might read was once kept for good, 1 to 2 GB here; now only a job's and a stepper's hold one, for a while.
CHECKED_LOOPS = {
    "printed": """\
def main() -> Void
  total = 0
  for i in 0...8000
    junk = 0
    for j in 0...2000
      junk += "x#{j}".size
    end
    puts("line #{i} #{junk}")
    total += junk
  end
  puts(total)
end
""",
    "crashed": """\
def churn(n: Int) -> Int
  t = 0
  for i in 0...n
    t += "junk-#{i}-pad".size
  end
  t
end

def worker(k: Int) -> Result[Int]
  _ = churn(3000)
  Task.sleep(0)
  _ = churn(3000)
  if k >= 0
    puts(10 / (k - k))
  end
  ok(k)
end

def main() -> Void
  n = 0
  for k in 0...2000
    t = Task.spawn { worker(k) }
    case Task.await(t)
      ok(_) -> n += 1
      error(_) -> n += 2
    end
  end
  puts(n)
end
""",
}


# A print of 3 KB every round into a pipe that is read slowly, so the task parks in the middle of a print with the
# text it was given, and evacuations run before the rest goes out.
SLOW_READER = """\
def main() -> Void
  pad = "p" * 3000
  t = 0
  for i in 0...300
    for j in 0...400
      t += "#{pad}#{j}".size
    end
    puts("line #{i} #{pad}")
  end
  puts(t)
end
"""


@contextlib.contextmanager
def started(bytecode, mode, **streams):
    """A run of BYTECODE whose output the test reads itself: killed after 2 minutes (scaled), which ends the read, and
    at the end of the block if it still runs."""
    child = subprocess.Popen([str(part) for part in (*vm_command(), *FLAGS, "--", bytecode)], stdout=subprocess.PIPE,
                             env=vm_environment({"AGENTICA_GC_YOUNG": mode}), **streams)
    watchdog = threading.Timer(scaled(120), child.kill)
    watchdog.start()
    try:
        with child.stdout:
            yield child
    finally:
        watchdog.cancel()
        if child.returncode is None:
            child.kill()
            child.wait()


def test_a_print_that_waits_for_a_slow_reader_keeps_its_text(tmp_path):
    bytecode = program(tmp_path, "slow", SLOW_READER)
    for mode in young_modes():
        with started(bytecode, mode) as child:
            time.sleep(0.5)
            lines = b"".join(iter(lambda: time.sleep(0.01) or child.stdout.read1(16384), b"")).decode().splitlines()
            assert (child.wait(), len(lines), lines[-2:]) == (0, 301, ["line 299 " + "p" * 3000, "360327000"]), mode


@pytest.mark.parametrize("name, last", [("printed", "71120000"), ("crashed", "4000"), ("grid", "1000 64"),
                                        ("lazy", "400 keep-399-276890 22228000")])
def test_a_long_loop_in_the_check_mode_gives_its_chunks_back(tmp_path, name, last):
    """The chunks of the check mode are outside the collector's heap, so the measure is the peak memory of the
    process."""
    if "check" not in young_modes() or without_collector():
        if WINDOWS:
            skip(SKIP_HOST_ONLY, NO_CHECK_MODE)
        skip(SKIP_BUILD, "a sanitizer build has no collector")
    bytecode = program(tmp_path, name, CHECKED_LOOPS.get(name) or GROWING_LOOPS[name])
    with started(bytecode, "check", stderr=subprocess.DEVNULL) as child:
        lines = child.stdout.read().decode().splitlines()
        _, status, usage = os.wait4(child.pid, 0)
        child.returncode = os.waitstatus_to_exitcode(status)
    peak = usage.ru_maxrss / (1 << 20 if TARGET_OS == "darwin" else 1 << 10)
    assert (child.returncode, lines[-1:]) == (0, [last]) and peak < 256, peak


# What a task leaves in a table of the run and another task reads after the first one's chunks are gone: the function
# of a Native.callback, which the run makes once for each signature, and the label of a profile section. Both tasks
# print, so the check mode must see a missed escape with a job of the output going on.
RUN_TABLES = """\
extern "libc.so.6"
  callback Cmp(a: C.Pointer, b: C.Pointer) -> C.Int32
  def qsort(base: C.Pointer, n: C.Long, size: C.Long, cmp: Cmp) -> Void
end

def churn(n: Int) -> Int
  t = 0
  for i in 0...n
    t += "junk-#{i}-pad".size
  end
  t
end

def by_value(a: C.Pointer, b: C.Pointer) -> Int
  Native.get_int32(a, 0) - Native.get_int32(b, 0)
end

def sort_some(seed: Int) -> String
  _ = churn(5000)
  Task.sleep(1)
  _ = churn(5000)
  buf = Native.memory_pointer(4 * 8)
  for i in 0...8
    Native.put_int32(buf, i * 4, (i * 7 + seed) % 11)
  end
  cmp = Native.callback(Cmp, &by_value)
  label = "section-#{seed % 2}-#{churn(3)}"
  System.Profile.measure(label) do qsort(buf, 8, 4, cmp) end
  out = (0...8).to_a.map { |i| Native.get_int32(buf, i * 4).to_s }.join(",")
  Native.close(cmp)
  puts("sorted #{seed}")
  _ = churn(100000)
  out
end

def main() -> Void
  a = Task.spawn { sort_some(1) }
  puts(Task.await(a))
  _ = churn(100000)
  b = Task.spawn { sort_some(2) }
  puts(Task.await(b))
  puts(sort_some(3))
end
"""


@host_only(not TARGET_OS.startswith("linux"), "the program names the C library by glibc's file, libc.so.6")
def test_what_a_task_leaves_in_the_tables_of_the_run_outlives_its_chunks(tmp_path):
    bytecode = program(tmp_path, "tables", RUN_TABLES)
    output = "sorted 1\n0,1,3,4,6,7,8,10\nsorted 2\n0,1,2,4,5,7,8,9\nsorted 3\n1,2,3,5,6,8,9,10\n"
    for mode in young_modes():
        result = vm(bytecode, env={"AGENTICA_GC_YOUNG": mode})
        assert (result.code, result.stdout) == (0, output), (mode, result.stderr)
        # The profile trace, which keeps the labels, needs one scheduler.
        env = vm_environment({"AGENTICA_GC_YOUNG": mode, "AGENTICA_VM_TRACE": "profile",
                              "AGENTICA_VM_TRACE_FILE": tmp_path / ("tables-%s.trace" % mode)})
        result = run([*vm_command(), "--schedulers", "1", "--", bytecode], env=env)
        assert (result.code, result.stdout) == (0, output), (mode, result.stderr)


# The end of a detached job inside a turn (#2239). At one scheduler a callback of native code that prints more than
# the output holds runs the loop while it waits (agc_io_pause), and that drain ends the detached jobs that are ready:
# here the close of a file on /dev/full that a cancelled task owned, whose flush fails. Its `done` half keeps the
# error on the handle, which main reads after its own chunks are gone, so the error must not be made in them.
# This relies on work_close finishing in the libuv pool before noisy() finishes writing; a slow pool makes the test
# pass without exercising the drain, never fail.
DETACHED_IN_A_CALLBACK = """\
extern "libc.so.6"
  callback Cmp(a: C.Pointer, b: C.Pointer) -> C.Int32
  def qsort(base: C.Pointer, n: C.Long, size: C.Long, cmp: Cmp) -> Void
end

def churn(n: Int) -> Int
  t = 0
  for i in 0...n
    t += "junk-#{i}-pad".size
  end
  t
end

def noisy(a: C.Pointer, b: C.Pointer) -> Int
  for k in 0...3000
    puts("line #{k} #{"p" * 80}")
  end
  Native.get_int32(a, 0) - Native.get_int32(b, 0)
end

def owner(handles: Channel[File.Handle], never: Channel[Int]) -> Int
  file = File.open("/dev/full", "write").unwrap!
  _ = File.write(file, "lost", 1000)
  handles.send(file, 60000).unwrap!
  never.recv(600000).unwrap_or(0)
end

def main() -> Void
  _ = churn(5000)
  handles: Channel[File.Handle] = Channel.new(1)
  never: Channel[Int] = Channel.new()
  w = Task.spawn { owner(handles, never) }
  file = handles.recv(60000).unwrap!
  Task.sleep(5)
  Task.cancel(w)
  buf = Native.memory_pointer(8)
  Native.put_int32(buf, 0, 2)
  Native.put_int32(buf, 4, 1)
  qsort(buf, 2, 4, Native.callback(Cmp, &noisy))
  _ = churn(100000)
  Task.sleep(1)
  IO.inspect(File.close(file, 1000))
end
"""


@host_only(not TARGET_OS.startswith("linux"), "the program names glibc's libc.so.6 and writes to /dev/full")
def test_a_detached_job_that_a_callback_ends_makes_no_value_in_its_task_chunks(tmp_path):
    bytecode = program(tmp_path, "detached-callback", DETACHED_IN_A_CALLBACK)
    for mode in young_modes():
        result = run([*vm_command(), "--schedulers", "1", "--", bytecode],
                     env=vm_environment({"AGENTICA_GC_YOUNG": mode}), timeout=scaled(60))
        lines = result.stdout.splitlines()
        assert (result.code, len(lines)) == (0, 3001), (mode, result.stderr)
        assert lines[-1].startswith('error("filesystem: cannot write the file'), (mode, lines[-1])
        assert lines[-1].endswith(', kind: "io.failed", code: 28)'), (mode, lines[-1])


# A task that measures more labels than the profile has sections (4096): the rest share one section, whose label the
# task makes and the report of the run reads after the task's chunks are gone.
MANY_SECTIONS = """\
def churn(n: Int) -> Int
  t = 0
  for i in 0...n
    t += "junk-#{i}-pad".size
  end
  t
end

def work() -> Int
  t = churn(5000)
  Task.sleep(1)
  for k in 0...4200
    t += System.Profile.measure("label-#{k}") do k end
  end
  for k in 0...3000
    t += System.Profile.measure("label-x#{k}") do churn(20) end
  end
  t + churn(200000)
end

def main() -> Void
  w = Task.spawn { work() }
  puts(Task.await(w))
  _ = churn(200000)
end
"""


def test_the_label_of_the_shared_profile_section_outlives_its_task(tmp_path):
    bytecode = program(tmp_path, "sections", MANY_SECTIONS)
    for mode in young_modes():
        path = tmp_path / ("sections-%s.trace" % mode)
        env = vm_environment({"AGENTICA_GC_YOUNG": mode, "AGENTICA_VM_TRACE": "profile", "AGENTICA_VM_TRACE_FILE": path})
        result = run([*vm_command(), "--schedulers", "1", "--", bytecode], env=env)
        assert (result.code, result.stdout) == (0, "12400680\n"), (mode, result.stderr)
        # A build without the trace (TRACE=0) writes no file.
        assert not path.exists() or "name=[overflow]" in path.read_text(encoding="utf-8"), mode


# A call 9000 frames deep leaves a register file of some 300,000 registers. An evacuation makes it small again
# (evacuate in vm/task.c), and a second deep call, after 1.5 million strings, grows it again and returns the same sum.
DEEP_THEN_FLAT = """\
def deep(n: Int, a: Int, b: Int, c: Int, d: Int, e: Int, f: Int, g: Int, h: Int) -> Int
  return a + b + c + d + e + f + g + h if n == 0
  x1 = (a + 1) % 1000
  x2 = (b + x1) % 1000
  x3 = (c + x2) % 1000
  x4 = (d + x3) % 1000
  x5 = (e + x4) % 1000
  x6 = (f + x5) % 1000
  x7 = (g + x6) % 1000
  x8 = (h + x7) % 1000
  y = deep(n - 1, x1, x2, x3, x4, x5, x6, x7, x8)
  y % 1000003 + x8 % 7 + x1 % 3 + x2 % 5 + x3 % 11 + x4 % 13 + x5 % 17 + x6 % 19 + x7 % 23
end

def churn(n: Int) -> Int
  t = 0
  for i in 0...n
    t += "junk-#{i}-padpadpad-#{i * 3}".size
  end
  t
end

def work() -> String
  first = deep(9000, 1, 2, 3, 4, 5, 6, 7, 8)
  kept = "kept-#{first}"
  made = churn(1500000)
  "#{kept} #{made} #{deep(9000, 1, 2, 3, 4, 5, 6, 7, 8) == first}"
end

def main() -> Void
  t = Task.spawn { work() }
  puts(Task.await(t))
end
"""


def test_a_deep_call_before_and_after_evacuations_gives_the_same_value(tmp_path):
    bytecode = program(tmp_path, "deep", DEEP_THEN_FLAT)
    outputs, sizes = {}, {}
    for mode in young_modes():
        path = tmp_path / ("deep-%s.trace" % mode)
        outputs[mode] = vm(bytecode, env={"AGENTICA_GC_YOUNG": mode, "AGENTICA_VM_TRACE": "gc",
                                          "AGENTICA_VM_TRACE_FILE": path})
        trace = path.read_text(encoding="utf-8") if path.exists() else ""
        sizes[mode] = [int(n) for n in re.findall(r" gc evacuate task=\d+ copied=\d+ registers=(\d+)", trace)]
        assert len(sizes[mode]) == trace.count(" gc evacuate task="), mode
    for mode, result in outputs.items():
        assert (result.code, result.stdout, result.stderr) == (0, outputs["off"].stdout, ""), mode
    assert re.fullmatch(r"kept-\d+ \d+ true\n", outputs["off"].stdout)
    # The register file of the deep call is halved at each evacuation of the flat part (a build without the trace,
    # TRACE=0, shows none), down to a size the second deep call has to grow.
    for seen in sizes.values():
        assert not seen or (max(seen) > 100000 and min(seen) < 4096), seen


# Every stepper whose state holds values, with blocks that make garbage, so evacuations run while each is on the
# stack and follow its state (the `evac` hook of agc_stepper): Lazy sources, stages and terminals, a line writer and
# File.each_line, Task.map, a regex search, the two string distances, a zlib step and Profile.measure (a stepper only
# with the profile on, which needs one scheduler).
STEPPERS = """\
import Regex from "std/regex"

def churn(n: Int, k: Int) -> Int
  t = 0
  for i in 0...n
    t += "junk-#{i}-#{k}-padpadpad".size
  end
  t
end

def cube(n: Int) -> Result[String]
  ok("cube-#{n * n * n}-#{churn(300, n)}")
end

def main() -> Void
  out = System.args()[0]
  written = (0...2000).lazy.map { |n| "row-#{n}-#{churn(200, n)}" }.write_lines(out, 60000)
  read = File.each_line(out, 1024, 60000) do |line|
    return error("short") if line.size + churn(200, line.size) % 7 < 5
    ok()
  end
  seen = File.read_text(out, 60000).unwrap!.size
  sliced = (0...3000).lazy.map { |n| "s#{n}-#{churn(100, n)}" }.each_slice(7).map { |g| g.join("+").size }.to_a.unwrap!
  chunks = (0...3000).lazy.map { |n| "c#{n / 5}-#{churn(100, n) % 3}" }.chunk_while { |a, b| a.size == b.size }
  runs = chunks.reduce(0) do |sum, chunk| sum + chunk.size + chunk[0].size end
  flat = (0...1500).lazy.flat_map { |n| ["f#{n}", "g#{n}-#{churn(100, n)}"] }.with_index do |s, index| s.size + index end
  flat_sum = flat.reduce(0) do |sum, n| sum + n end
  cubes = Task.map((1..300).to_a, 16, 60000, &cube)
  text = (0...300000).to_a.map { |n| "w#{n} #{n % 10}" }.join(" ")
  found = Regex.find_all(text, Regex.compile("w[0-9]+7 ").unwrap!).map do |m| "#{m.start}" end
  left = (0...6000).to_a.map { |n| "#{n % 10}" }.join("")
  right = (0...6000).to_a.map { |n| "#{(n * 7) % 10}" }.join("")
  packed = (0...600).lazy.map { |n| "z#{n}-#{churn(150, n)}-".bytes }.gzip.to_a.unwrap!
  round = packed.lazy.gunzip.map { |b| b.size + churn(150, b.size) % 2 }.reduce(0) do |sum, n| sum + n end
  big = Bytes.concat([("abcdefgh" * 400000).bytes].lazy.gzip.to_a.unwrap!)
  parts = [big].lazy.gunzip.map { |b| b.size + churn(3000, b.size) % 2 }.reduce(0) do |sum, n| sum + n end
  measured = System.Profile.measure("steppers-#{seen}") do churn(40000, 1) end
  puts("#{written} #{read.ok?} #{seen} #{sliced.size} #{sliced[428]} #{runs} #{flat_sum}")
  puts("#{cubes.size} #{cubes[299]} #{found.size} #{found[30]} #{left.edit_distance(right)} #{left.jaro_winkler(right)}")
  puts("#{measured} #{Bytes.concat(packed).size > 100} #{round} #{parts}")
end
"""


def test_the_state_of_each_stepper_is_followed_by_evacuations(tmp_path):
    bytecode = program(tmp_path, "steppers", STEPPERS)
    output = ('ok() true 26890 429 43 ok(3015) ok(4518780)\n300 ok("cube-27000000-6490") 29999 2109 4800 0.88\n'
              '868890 true ok(5890) ok(3200000)\n')
    for mode in young_modes():
        path = tmp_path / ("steppers-%s.trace" % mode)
        env = {"AGENTICA_GC_YOUNG": mode, "AGENTICA_VM_TRACE": "gc,profile", "AGENTICA_VM_TRACE_FILE": path}
        result = run([*vm_command(), "--schedulers", "1", "--", bytecode, tmp_path / ("rows-%s.txt" % mode)],
                     env=vm_environment(env))
        assert (result.code, result.stdout, result.stderr) == (0, output, ""), mode
        # A build without the trace (TRACE=0) writes no file.
        if mode != "off" and path.exists():
            assert path.read_text(encoding="utf-8").count(" gc evacuate task=") > 50, mode


# A value of each young layout, held in main's registers while churn makes about 20 MB of strings, so evacuations copy
# them out of their chunks: long lists (trie branches and leaves of values, Floats and Float32s), struct, enum, map
# with a deleted key, set, closure, Result, range, bytes, and JSON objects with and without a sorted copy of their
# members (a lookup reads the copy).
EVERY_LAYOUT = """\
struct Point
  x: Int
  label: String
end

enum Shape
  Dot
  Box(Int, String)
end

def describe(shape: Shape) -> String
  case shape
    Shape.Dot -> "dot"
    Shape.Box(n, name) -> "box #{n} #{name}"
  end
end

def churn(rounds: Int) -> Int
  total = 0
  for i in 0...rounds
    total += "garbage-#{i}-padding-padding".size
  end
  total
end

def main() -> Void
  words = (0...2000).to_a.map { |i| "w#{i}" }
  ints = (0...2000).to_a
  floats = (0...100).to_a.map { |i| i.to_f / 4.0 }
  narrow = (0...100).to_a.map { |i| i.to_float32 }
  points = (0...300).to_a.map { |i| Point(x: i, label: "p#{i}") }
  shapes: List[Shape] = [Shape.Dot, Shape.Box(7, "seven")]
  table: Map[String, Point] = {}
  for p in points
    table = table.put(p.label, p)
  end
  table = table.delete("p5")
  seen = Set.new(words)
  keys = (0...10).to_a.reverse.map { |i| "\\"k#{i}\\": #{i}" }.join(", ")
  doc = JSON.parse("{#{keys}, \\"list\\": [1, \\"two\\", 3.5]}").unwrap!
  plain = JSON.parse("{\\"a\\": 1, \\"b\\": [true, null]}").unwrap!
  ordered = JSON.parse("{#{(0...10).to_a.map { |i| "\\"k#{i}\\": #{i}" }.join(", ")}}").unwrap!
  data = "bytes-value".bytes
  span = 3..9
  parsed = "42".to_i
  base = points.size
  add = ->(n: Int) { n + base + words.size }
  garbage = churn(400000)
  puts("#{words.size} #{words[1999]} #{ints.sum} #{floats.sum} #{narrow[99]} #{narrow.size}")
  puts("#{points[299].label} #{shapes.map { |s| describe(s) }.join(",")}")
  puts("#{table.size} #{table.get("p299").unwrap!.x} #{table.get("p5").some?} #{table.keys.first}")
  puts("#{seen.size} #{seen.include?("w1234")} #{seen.include?("w2000")}")
  puts("#{doc} #{doc.get("k3").unwrap!} #{plain}")
  puts("#{ordered.get("k7").unwrap!} #{ordered}")
  puts("#{data.size} #{span.to_a.sum} #{parsed.unwrap!} #{add.call(1)} #{garbage > 0}")
end
"""


def test_values_of_every_young_layout_read_the_same_after_evacuations(tmp_path):
    bytecode = program(tmp_path, "every", EVERY_LAYOUT)
    for mode in young_modes():
        path = tmp_path / ("every-%s.trace" % mode)
        result = vm(bytecode, env={"AGENTICA_GC_YOUNG": mode, "AGENTICA_VM_TRACE": "gc", "AGENTICA_VM_TRACE_FILE": path})
        assert (result.code, result.stdout, result.stderr) == (0, EVERY_LAYOUT_OUTPUT, ""), mode
        trace = path.read_text(encoding="utf-8") if path.exists() else ""
        evacuations = len(re.findall(r" gc evacuate task=", trace))
        # A build without the trace (TRACE=0) writes no lines at all.
        if mode != "off" and trace:
            assert evacuations > 0, mode
        else:
            assert evacuations == 0, mode


EVERY_LAYOUT_OUTPUT = """\
2000 w1999 1999000 1237.5 99.0 100
p299 dot,box 7 seven
299 299 false p0
2000 true false
{"k9":9,"k8":8,"k7":7,"k6":6,"k5":5,"k4":4,"k3":3,"k2":2,"k1":1,"k0":0,"list":[1,"two",3.5]} 3 {"a":1,"b":[true,null]}
7 {"k0":0,"k1":1,"k2":2,"k3":3,"k4":4,"k5":5,"k6":6,"k7":7,"k8":8,"k9":9}
11 42 42 2301 true
"""


# Native frames whose blocks make garbage, so evacuations run inside select, sort_by and reduce: what they have kept,
# sorted and folded so far is forwarded in place (agc_native_evac), and the output depends on every item.
NATIVE_FRAMES = """\
struct Rec
  id: Int
  name: String
end

def main() -> Void
  recs = (0...200000).to_a.map { |i| Rec(id: i, name: "rec-#{i * 7919 % 200000}") }
  kept = recs.select { |r| "#{r.name}-#{r.id}".size % 3 != 0 }
  ordered = kept.sort_by { |r| "#{r.name}/#{r.id % 7}" }
  total = ordered.reduce(0) do |acc, r|
    (acc * 31 + r.id + "#{r.name}:#{acc % 10}".size) % 1000003
  end
  puts("#{kept.size} #{ordered[0].name} #{ordered[ordered.size - 1].name} #{total}")
end
"""


def test_select_sort_by_and_reduce_give_the_same_values_across_evacuations(tmp_path):
    bytecode = program(tmp_path, "natives", NATIVE_FRAMES)
    for mode in young_modes():
        result = vm(bytecode, env={"AGENTICA_GC_YOUNG": mode})
        assert (result.code, result.stdout, result.stderr) == (0, "150330 rec-0 rec-99994 569670\n", ""), mode


def boehm_objects(bytecode, tmp_path, mode):
    """The objects the collector gave the program's turns one by one, from the gc trace's alloc lines."""
    path = tmp_path / ("young-%s.trace" % mode)
    result = vm(bytecode, env={"AGENTICA_GC_YOUNG": mode, "AGENTICA_VM_TRACE": "gc", "AGENTICA_VM_TRACE_FILE": path})
    assert result.code == 0, result.stderr
    lines = path.read_text(encoding="utf-8").splitlines()
    counts = [re.search(r" alloc sched=[0-9]+ scanned_objects=([0-9]+) .*atomic_objects=([0-9]+)", line)
              for line in lines]
    return [sum(int(match.group(k)) for match in counts if match) for k in (1, 2)]


def test_young_chunks_take_most_values_off_the_collector(tmp_path):
    """The point of the chunks (#2175): one collector allocation per chunk, not one per value, when most values die
    young (the values that live through an evacuation are copied into the collector one by one)."""
    if without_collector():
        skip(SKIP_BUILD, "a sanitizer build has no collector")
    bytecode = program(tmp_path, "state", GROWING_LOOPS["state"])
    off = boehm_objects(bytecode, tmp_path, "off")
    full = boehm_objects(bytecode, tmp_path, "all")
    assert full[0] * 10 < off[0] and full[1] * 10 < off[1], (off, full)


FAN_OUT = """\
def work(n: Int) -> Int
  total = 0
  i = 0
  while i < n
    total = total + i % 7
    i = i + 1
  end
  return total
end

def main() -> Void
  tasks = (1..16).to_a.map do |k|
    Task.spawn(&work, 20000 + k)
  end
  sum = 0
  for t in tasks
    sum = sum + Task.await(t)
  end
  puts(sum)
end
"""


def expected_fan_out():
    return sum(sum(i % 7 for i in range(20000 + k)) for k in range(1, 17))


@RACE
def test_tasks_on_four_schedulers_give_the_exact_sum(tmp_path, repeats):
    bytecode = program(tmp_path, "fan", FAN_OUT)
    for _ in range(repeats):
        result = vm(bytecode)
        assert (result.code, result.stdout, result.stderr) == (0, "%d\n" % expected_fan_out(), "")


# OpenSSL.Digest.sha256 runs without the shared lock (vm/crypto.c), so eight tasks hash 64 KiB each at once.
SHA256_TASKS = """\
def digest(seed: Int) -> Result[List[Int]]
  data = (0..65535).to_a.map do |i|
    (i * 31 + seed * 7 + i / 256) % 256
  end
  return ok(OpenSSL.Digest.sha256(try Bytes.from_list(data)).to_a)
end

def main() -> Void
  results = Task.map((1..8).to_a, 8, 30000, &digest)
  for r in results
    puts(r.unwrap!)
  end
end
"""


def test_sha256_in_eight_tasks_on_four_schedulers_matches_hashlib(tmp_path):
    result = vm(program(tmp_path, "sha256", SHA256_TASKS))
    assert (result.code, result.stderr) == (0, "")
    expected = [list(hashlib.sha256(bytes((i * 31 + seed * 7 + i // 256) % 256 for i in range(65536))).digest())
                for seed in range(1, 9)]
    assert [json.loads(line) for line in result.stdout.splitlines()] == expected


# Ref.new adds to one atomic counter from every scheduler. Eight tasks make Refs at once, and a relay of eight tasks
# passes a Ref on through channels, each making a new one after it gets the last. The checks are Python's, on the
# printed Refs: all differ, each task's grow, a relay's new Ref sorts after the one it got, and main's last Ref, made
# after every task ended, after all of them.
REF_TASKS = """\
struct Link
  from: Channel[Ref]
  to: Channel[Ref]
end

def maker(k: Int) -> Int
  for _ in 0...300
    puts("made #{k} #{Ref.new()}")
  end

  k
end

def stage(link: Link) -> Result[Void]
  got = try link.from.recv(10000)
  made = Ref.new()
  puts("relay #{got} #{made}")
  link.to.send(made, 10000)
end

def main() -> Void
  makers = (1..8).to_a.map do |k| Task.spawn(&maker, k) end
  channels: List[Channel[Ref]] = (0..8).to_a.map do |_| Channel.new(1) end
  stages = (0...8).to_a.map do |i| Task.spawn(&stage, Link(from: channels[i], to: channels[i + 1])) end
  _ = channels[0].send(Ref.new(), 10000)
  for t in stages
    _ = Task.await(t)
  end

  for t in makers
    _ = Task.await(t)
  end

  puts("last #{Ref.new()}")
end
"""


def ref_numbers(line):
    return [int(n) for n in re.findall(r"<Ref (\d+)>", line)]


@RACE
def test_refs_made_on_four_schedulers_differ_and_follow_creation(tmp_path, repeats):
    bytecode = program(tmp_path, "refs", REF_TASKS)
    for _ in range(repeats):
        result = vm(bytecode)
        assert (result.code, result.stderr) == (0, "")
        lines = result.stdout.splitlines()
        made = {}
        relays = []
        for line in lines:
            words = line.split(" ", 2)
            if words[0] == "made":
                made.setdefault(words[1], []).extend(ref_numbers(line))
            elif words[0] == "relay":
                relays.append(ref_numbers(line))
        assert sorted(made) == [str(k) for k in range(1, 9)]
        assert all(len(refs) == 300 and refs == sorted(set(refs)) for refs in made.values())
        assert len(relays) == 8 and all(got < new for got, new in relays)
        assert sorted(new for _, new in relays) == [new for _, new in sorted(relays)]
        everything = [n for refs in made.values() for n in refs] + [new for _, new in relays]
        assert len(set(everything)) == len(everything) == 8 * 300 + 8
        (last,) = ref_numbers(lines[-1])
        assert lines[-1].startswith("last ") and last > max(everything)


# Cipher and CMAC run without the shared lock (vm/crypto.c), so eight tasks encrypt, decrypt and MAC 64 KiB each at
# once, which fills OpenSSL's fetch caches from several schedulers (vm/tools/tsan.supp names their wrappers). Each
# task's answer must equal the same work done again in one task after the parallel run.
CIPHER_TASKS = """\
def work(seed: Int) -> Result[String]
  bytes = (0..65535).to_a.map do |i|
    (i * 13 + seed * 5) % 256
  end
  data = try Bytes.from_list(bytes)
  key = data.drop(8).take(24)
  iv = data.take(8)
  sealed = try OpenSSL.Cipher.des_ede3_cbc_encrypt(key, iv, data)
  opened = try OpenSSL.Cipher.des_ede3_cbc_decrypt(key.take(16), iv, try OpenSSL.Cipher.des_ede3_cbc_encrypt(key.take(16), iv, data))
  aes = try OpenSSL.CMAC.aes(key.take(16), data)
  tdes = try OpenSSL.CMAC.des_ede3(key, data)
  return ok("#{OpenSSL.Digest.sha256_hexdigest(sealed)} #{opened == data} #{OpenSSL.Digest.hexencode(aes + tdes)}")
end

def main() -> Void
  results = Task.map((1..8).to_a, 8, 30000, &work)
  for seed in 1..8
    puts(results[seed - 1].unwrap! == work(seed).unwrap!)
  end
end
"""


def test_cipher_and_cmac_in_eight_tasks_on_four_schedulers_match_one_task(tmp_path):
    result = vm(program(tmp_path, "cipher", CIPHER_TASKS))
    assert (result.code, result.stdout, result.stderr) == (0, "true\n" * 8, "")


# AES-256-GCM runs without the shared lock too (vm/crypto.c) and the KDFs and RSA key generation on the compute pool,
# so eight tasks seal, open, derive, generate and sign at once, which fills OpenSSL's cipher, KDF and key caches from
# several schedulers and pool threads (vm/tools/tsan.supp names their wrappers). Each task's answer must equal the
# same work done again in one task after the parallel run.
GCM_KDF_TASKS = """\
def work(seed: Int) -> Result[String]
  bytes = (0..65535).to_a.map do |i|
    (i * 7 + seed * 3) % 256
  end
  data = try Bytes.from_list(bytes)
  key = try OpenSSL.KDF.pbkdf2_hmac_sha256(data.take(16), data.drop(16).take(16), 200, 32)
  iv = data.take(12)
  sealed = try OpenSSL.Cipher.aes_256_gcm_encrypt(key, iv, data, data.take(seed))
  opened = try OpenSSL.Cipher.aes_256_gcm_decrypt(key, iv, sealed, data.take(seed))
  scrypt = try OpenSSL.KDF.scrypt(data.take(8), key, 256, 4, 2, 32)
  rsa = try OpenSSL.PKey.generate_key("RSA")
  pss = rsa.verify_pss(rsa.sign_pss(data), data)
  signed = pss and rsa.verify(rsa.sign(data, digest: "SHA512"), data, "SHA512")
  digest = OpenSSL.Digest.sha256_hexdigest(sealed)
  return ok("#{digest} #{opened == data} #{OpenSSL.Digest.hexencode(scrypt)} #{signed}")
end

def main() -> Void
  results = Task.map((1..8).to_a, 8, 30000, &work)
  for seed in 1..8
    puts(results[seed - 1].unwrap! == work(seed).unwrap!)
  end
end
"""


def test_gcm_and_kdf_in_eight_tasks_on_four_schedulers_match_one_task(tmp_path):
    result = vm(program(tmp_path, "gcm-kdf", GCM_KDF_TASKS))
    assert (result.code, result.stdout, result.stderr) == (0, "true\n" * 8, "")


# OpenSSL.RSA.public_encrypt_oaep runs without the shared lock (vm/crypto.c), so eight tasks decode the fixture key of
# tests/fixtures/rsa/ (on stdin) and encrypt with it at once, which fills OpenSSL's decoder and key caches from several
# schedulers (vm/tools/tsan.supp names the wrapper). The ciphertexts are random: each has the key's 256 bytes and no
# two are the same.
RSA_TASKS = """\
def work(pem: String, seed: Int) -> Result[List[String]]
  data = try Bytes.from_list([seed, seed + 1, seed + 2])
  sealed = (1..20).to_a.map do |_: Int|
    OpenSSL.Digest.hexencode(OpenSSL.RSA.public_encrypt_oaep(pem, data).unwrap!)
  end
  return ok(sealed)
end

def main() -> Void
  pem = IO.read()
  results = Task.map((1..8).to_a, 8, 30000) do |seed: Int|
    work(pem, seed)
  end
  all = results.flat_map do |r: Result[List[String]]|
    r.unwrap!
  end
  sized = all.all? do |h: String|
    h.size == 512
  end
  puts("#{all.size} #{all.uniq.size} #{sized}")
end
"""


def test_rsa_oaep_in_eight_tasks_on_four_schedulers(tmp_path):
    pem = (FIXTURES / "rsa" / "public.pem").read_text(encoding="ascii")
    result = vm(program(tmp_path, "rsa", RSA_TASKS), stdin=pem)
    assert (result.code, result.stdout, result.stderr) == (0, "160 160 true\n", "")


# SecureRandom runs without the shared lock (vm/crypto.c; OpenSSL 3 keeps one generator per thread), so eight tasks
# draw at once. 64 KiB of bytes and a uuid from each task repeat with negligible chance (2 ** -122 per uuid pair).
SECURE_RANDOM_TASKS = """\
def draw(seed: Int) -> Result[String]
  data = OpenSSL.Random.random_bytes(65536)
  return ok("#{OpenSSL.Digest.hexencode(data)} #{OpenSSL.Random.uuid}")
end

def main() -> Void
  results = Task.map((1..8).to_a, 8, 30000, &draw)
  for r in results
    puts(r.unwrap!)
  end
end
"""


def test_secure_random_in_eight_tasks_on_four_schedulers_gives_distinct_draws(tmp_path):
    result = vm(program(tmp_path, "secure_random", SECURE_RANDOM_TASKS))
    assert (result.code, result.stderr) == (0, "")
    draws = [line.split(" ") for line in result.stdout.splitlines()]
    assert len(draws) == 8
    assert all(len(data) == 2 * 65536 and len(uuid) == 36 for data, uuid in draws)
    assert len({data for data, _ in draws}) == len({uuid for _, uuid in draws}) == 8


PRINTERS = """\
def printer(id: Int) -> Int
  i = 0
  while i < 2000
    puts("task #{id} line #{i} xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx")
    i = i + 1
  end
  return id
end

def main() -> Void
  tasks = (1..8).to_a.map do |k|
    Task.spawn(&printer, k)
  end
  for t in tasks
    Task.await(t)
  end
  IO.warn("done")
end
"""


@RACE
def test_prints_from_eight_tasks_stay_whole_lines(tmp_path, repeats):
    bytecode = program(tmp_path, "printers", PRINTERS)
    line = re.compile(r"task ([1-8]) line (\d+) x{40}")
    for _ in range(repeats):
        result = vm(bytecode)
        assert (result.code, result.stderr) == (0, "done\n")
        lines = result.stdout.splitlines()
        assert len(lines) == 16000
        last = {}
        for text in lines:
            match = line.fullmatch(text)
            assert match, text
            task, number = int(match.group(1)), int(match.group(2))
            assert number == last.get(task, -1) + 1
            last[task] = number


CHANNELS = """\
def producer(ch: Channel[Int]) -> Result[Int]
  i = 1
  while i <= 500
    try ch.send(i, 10000)
    i = i + 1
  end
  return ok(0)
end

def consumer(ch: Channel[Int]) -> Int
  total = 0
  while true
    case ch.recv(200)
      ok(n) -> total = total + n
      error(_) -> break
    end
  end
  return total
end

def main() -> Void
  ch: Channel[Int] = Channel.new(4)
  producers = (1..6).to_a.map do |_|
    Task.spawn(&producer, ch)
  end
  consumers = (1..3).to_a.map do |_|
    Task.spawn(&consumer, ch)
  end
  for p in producers
    _ = Task.await(p)
  end
  total = 0
  for c in consumers
    total = total + Task.await(c)
  end
  puts(total)
end
"""


@RACE
def test_a_contended_channel_loses_and_repeats_no_value(tmp_path, repeats):
    bytecode = program(tmp_path, "channels", CHANNELS)
    for _ in range(repeats):
        result = vm(bytecode)
        assert (result.code, result.stdout, result.stderr) == (0, "%d\n" % (6 * 500 * 501 // 2), "")


CALLS = """\
struct Call
  n: Int
  reply: Channel[Int]
end

struct Job
  id: Int
  inboxes: List[Channel[Call]]
end

def server(inbox: Channel[Call]) -> Int
  served = 0
  while true
    case inbox.recv(1)
      ok(call) ->
        call.reply.send(call.n * 2, 10000).unwrap!
        served += 1
      error(_) ->
        break if inbox.closed? and inbox.empty?
    end
  end
  served
end

def client(job: Job) -> Int
  total = 0
  for i in 1..300
    reply: Channel[Int] = Channel.new(1)
    job.inboxes[(job.id + i) % job.inboxes.size].send(Call(n: i, reply: reply), 10000).unwrap!
    waiting = true
    while waiting
      case reply.recv(1)
        ok(v) ->
          total += v
          waiting = false
        error(_) -> nil
      end
    end
  end
  total
end

def inbox(_: Int) -> Channel[Call]
  made: Channel[Call] = Channel.new(2)
  made
end

def main() -> Void
  inboxes = (1..4).to_a.map(&inbox)
  servers = inboxes.map do |inbox| Task.spawn(&server, inbox) end
  clients = (1..16).to_a.map do |id| Task.spawn(&client, Job(id: id, inboxes: inboxes)) end
  total = clients.map { |c| Task.await(c) }.sum
  for inbox in inboxes
    inbox.close
  end
  served = servers.map { |s| Task.await(s) }.sum
  puts("#{total} #{served}")
end
"""


# Each call has its own reply channel, the inboxes are full most of the time, and every receive has a 1 ms timeout, so
# sends, timer fires and retries race on the channel locks and the timer heaps (#1581): each reply still arrives once.
@RACE
def test_calls_with_reply_channels_and_short_timeouts_lose_no_reply(tmp_path, repeats):
    bytecode = program(tmp_path, "calls", CALLS)
    for _ in range(repeats):
        result = vm(bytecode)
        assert (result.code, result.stdout, result.stderr) == (0, "%d %d\n" % (16 * 300 * 301, 16 * 300), "")


LAZY_IO = """\
def producer(ch: Channel[Int]) -> Void
  for i in 1..500
    Result.unwrap!(ch.send(i, 60000))
  end
end

def consumer(ch: Channel[Int]) -> Int
  total = ch.lazy(60000).filter { |n| n > 0 }.reduce(0) do |sum, n| sum + n end
  return total.unwrap!
end

def lengths(path: String) -> Int
  total = File.foreach(path, 1024, 60000).map { |line| line.length }.reduce(0) do |sum, n| sum + n end
  return total.unwrap!
end

def main() -> Void
  path = System.args()[0]
  ch: Channel[Int] = Channel.new(4)
  producers = (1..6).to_a.map do |_|
    Task.spawn(&producer, ch)
  end
  consumers = (1..3).to_a.map do |_|
    Task.spawn(&consumer, ch)
  end
  readers = (1..4).to_a.map do |_|
    Task.spawn(&lengths, path)
  end
  for p in producers
    Task.await(p)
  end
  ch.close
  total = 0
  for c in consumers
    total = total + Task.await(c)
  end
  read = 0
  for r in readers
    read = read + Task.await(r)
  end
  puts(total)
  puts(read)
end
"""


# The steps of a terminal over a file take rt->sync around the line reader, and over a channel the channel's lock
# inside the receive: three ch.lazy consumers lose and repeat no value, and four File.foreach
# readers each read the whole file, on four schedulers.
@RACE
def test_lazy_terminals_over_a_contended_channel_and_a_file_on_four_schedulers(tmp_path, repeats):
    data = tmp_path / "lines.txt"
    data.write_text("".join("line %d\n" % k for k in range(2000)), encoding="utf-8")
    per_reader = sum(len("line %d" % k) for k in range(2000))
    bytecode = program(tmp_path, "lazy_io", LAZY_IO)
    for _ in range(repeats):
        result = vm(bytecode, args=[str(data)])
        expected = "%d\n%d\n" % (6 * 500 * 501 // 2, 4 * per_reader)
        assert (result.code, result.stdout, result.stderr) == (0, expected, "")


TIMED_WAITS = """\
struct Pair
  ping: Channel[Int]
  pong: Channel[Int]
end

def echo(p: Pair) -> Int
  n = 0
  while n < 2000
    v = p.ping.recv(5000).unwrap!
    p.pong.send(v + 1, 5000).unwrap!
    n += 1
  end
  return n
end

def lone(ch: Channel[Int]) -> Int
  start = Time.monotonic_ms()
  case ch.recv(40)
    ok(_) -> return -1
    error(_) -> return Time.monotonic_ms() - start
  end
end

def spin(stop: Channel[Int]) -> Int
  n = 0
  while !stop.recv(0).ok?
    n += 1
  end
  return n
end

def forever(ch: Channel[Int]) -> Int
  case ch.recv(600000)
    ok(v) -> return v
    error(_) -> return -1
  end
end

def main() -> Void
  p = Pair(ping: Channel.new(1), pong: Channel.new(1))
  worker = Task.spawn(&echo, p)
  total = 0
  for i in 0...2000
    p.ping.send(i, 5000).unwrap!
    total += p.pong.recv(5000).unwrap!
  end
  puts("#{total} #{Task.await(worker)}")
  stop: Channel[Int] = Channel.new(1)
  nobody: Channel[Int] = Channel.new(1)
  busy = Task.spawn(&spin, stop)
  waited = Task.await(Task.spawn(&lone, nobody))
  stop.send(1, 5000).unwrap!
  _ = Task.await(busy)
  puts(waited >= 39 && waited < 5000)
  idle: Channel[Int] = Channel.new(1)
  stuck = Task.spawn(&forever, idle)
  Task.sleep(0)
  Task.cancel(stuck)
  IO.inspect(idle.recv(20))
end
"""


# A timed channel wait starts its clock late (agc_task_park_within, #629): a ping-pong never needs it; a recv that
# nobody answers, beside a task that keeps the run queue busy (so on one scheduler the idle step never runs), still
# times out after its full timeout, started at the next turn boundary; a task cancelled while its recv is pending
# leaves nothing behind, and the next timed wait still times out.
@pytest.mark.parametrize("schedulers", ["1", SCHEDULERS])
def test_timed_channel_waits_keep_their_deadlines_and_a_pending_wait_is_cancelled(tmp_path, schedulers):
    bytecode = program(tmp_path, "timed_waits", TIMED_WAITS)
    result = run([*vm_command(), "--schedulers", schedulers, "--", bytecode], env=vm_environment({}),
                 timeout=scaled(60))
    expected = '%d 2000\ntrue\nerror("channel: timed out", kind: "channel.timeout")\n' % (2000 * 2001 // 2)
    assert (result.code, result.stdout, result.stderr) == (0, expected, "")


SLEEPERS = """\
def sleeper(ms: Int) -> Int
  Task.sleep(ms)
  return 1
end

def main() -> Void
  tasks = (1..1000).to_a.map do |k|
    Task.spawn(&sleeper, k % 40)
  end
  sum = 0
  for t in tasks
    sum = sum + Task.await(t)
  end
  puts(sum)
end
"""


@RACE
def test_a_thousand_sleepers_all_wake(tmp_path, repeats):
    bytecode = program(tmp_path, "sleepers", SLEEPERS)
    for _ in range(repeats):
        result = vm(bytecode)
        assert (result.code, result.stdout, result.stderr) == (0, "1000\n", "")


DRAWS = """\
def draw(n: Int) -> Int
  return Random.int(0, 1000)
end

def main() -> Void
  tasks = (1..2000).to_a.map do |k|
    Task.spawn(&draw, k)
  end
  sum = 0
  for t in tasks
    sum = sum + Task.await(t)
  end
  puts(sum)
end
"""


@RACE
def test_a_spawned_task_draws_from_its_own_stream_on_four_schedulers(tmp_path, repeats):
    # A child's stream is set before another scheduler can run it: a stream not yet set is all zero, and Random.int
    # never ended on it. With a seed, the draws are those of one scheduler.
    bytecode = program(tmp_path, "draws", DRAWS)
    one = run([*vm_command(), "--seed", "3", "--schedulers", "1", "--", bytecode], env=vm_environment())
    assert (one.code, one.stderr) == (0, "")
    for _ in range(repeats):
        result = vm(bytecode, "--seed", "3", timeout=scaled(30))
        assert (result.code, result.stdout, result.stderr) == (0, one.stdout, "")


CANCELS = """\
def slow(ms: Int) -> Result[Int]
  Task.sleep(ms)
  return ok(ms)
end

def delay(k: Int) -> Int
  if k % 2 == 0
    return 5000
  end
  return 0
end

def main() -> Void
  delays = (1..200).to_a.map do |k|
    delay(k)
  end
  results = Task.map(delays, 50, 100, &slow)
  done = 0
  for r in results
    if r.ok?
      done = done + 1
    end
  end
  puts(done)
  puts(Task.pending_count())
end
"""


@RACE
def test_task_map_cancels_its_late_items_on_every_scheduler(tmp_path, repeats):
    bytecode = program(tmp_path, "cancels", CANCELS)
    for _ in range(repeats):
        result = vm(bytecode)
        assert (result.code, result.stdout, result.stderr) == (0, "100\n0\n", "")


EXIT = """\
def spinner(n: Int) -> Int
  i = 0
  while true
    i = i + 1
  end
  return i
end

def quitter(n: Int) -> Int
  Task.sleep(20)
  puts("bye")
  System.exit(7)
  return n
end

def main() -> Void
  Task.spawn(&spinner, 1)
  Task.spawn(&spinner, 2)
  Task.spawn(&spinner, 3)
  puts(Task.await(Task.spawn(&quitter, 0)))
end
"""


@RACE
def test_system_exit_in_a_task_ends_a_run_whose_other_schedulers_spin(tmp_path, repeats):
    bytecode = program(tmp_path, "exit", EXIT)
    for _ in range(repeats):
        result = vm(bytecode)
        assert (result.code, result.stdout, result.stderr) == (7, "bye\n", "")


HELLO = """\
def main() -> Void
  puts("hi")
end
"""
# What a run under a low address space limit may end with: its output, or one line naming the thread or memory it could
# not get and exit status 70 (#1190: libuv's pool and the scheduler threads used to end with a bare SIGABRT).
REFUSED = re.compile(r"agentica: (cannot start (a scheduler thread|the I/O thread pool|the VM thread)( \([^)]*\))?: .*"
                     r"|out of memory)\n")


@host_only(not TARGET_OS.startswith("linux"), "ulimit -v of Linux")
@skip_if(other_binary(), SKIP_BUILD, "a sanitizer or GC stress build reserves more than the limits")
def test_a_start_under_a_low_ulimit_v_ends_with_one_line_and_status_70(tmp_path):
    # Each scheduler thread costs its stack and a malloc arena of glibc (64 MiB of address space), and the first file
    # step of the front end starts libuv's pool of four threads: the low limits refuse one or the other, depending on
    # the layout, and the last one refuses nothing. Below about 40 MB the dynamic loader fails first.
    source = tmp_path / "hello.agc"
    source.write_text(HELLO, encoding="utf-8")
    bytecode = compile_agc(source, tmp_path / "hello.agcb")

    def under(mb, words):
        return run(["sh", "-c", 'ulimit -v "$1" && shift && exec "$@"', "sh", str(mb * 1024), *words],
                   env=vm_environment({"AGENTICA_SCHEDULERS": SCHEDULERS}), timeout=scaled(60))

    # A sanitizer build (ASan reserves terabytes of shadow memory) cannot start under any of these limits.
    if "Sanitizer" in under(4096, [*vm_command(), "--", bytecode]).stderr:
        skip(SKIP_BUILD, "a sanitizer build reserves more address space than the limits")
    refused = []
    for mb in (90, 150, 250, 400, 4096):
        for words in ([*cli(), str(source)], [*vm_command(), "--", bytecode]):
            result = under(mb, words)
            if (result.code, result.stdout, result.stderr) == (0, "hi\n", ""):
                continue
            assert mb < 4096 and result.code == 70 and result.stdout in ("", "hi\n"), (mb, words, result)
            assert REFUSED.fullmatch(result.stderr), (mb, words, result)
            refused.append(result.stderr)
    assert any(line.startswith("agentica: cannot start") for line in refused), refused


# A malloc that refuses one size with ENOMEM (glibc's __libc_malloc for every other), and a read() that fails one size
# with ENOMEM as a FUSE server or a /proc file can, for the reads below.
REFUSING_SHIM = r"""#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <stddef.h>
#include <unistd.h>

void *__libc_malloc(size_t size);

void *malloc(size_t size) {
  if (size == 777777) {
    errno = ENOMEM;
    return NULL;
  }
  return __libc_malloc(size);
}

ssize_t read(int fd, void *buf, size_t size) {
  static ssize_t (*real)(int, void *, size_t);
  if (!real) real = (ssize_t (*)(int, void *, size_t))dlsym(RTLD_NEXT, "read");
  if (size == 555555) {
    errno = ENOMEM;
    return -1;
  }
  return real(fd, buf, size);
}
"""


@host_only(not TARGET_OS.startswith("linux"), "LD_PRELOAD of a glibc malloc")
@skip_if(other_binary(), SKIP_BUILD, "a sanitizer or GC stress build has its own malloc")
def test_a_read_that_gets_no_memory_ends_with_the_out_of_memory_line(tmp_path):
    """A read whose buffer the VM cannot get is out of memory, status 70 and the usual line, as in the collector; not
    a `cannot read` error that the program, or the CLI reading a source, would report as unreadable. A read() that
    fails with ENOMEM is an OS error like any other: the builtin's error value."""
    # make vm-sanitize-test builds dist/agentica with ASan, whose own malloc LD_PRELOAD does not replace.
    if b"__asan_init" in vm_binary().read_bytes():
        skip(SKIP_BUILD, "an ASan build has its own malloc, which LD_PRELOAD does not replace")
    shim = tmp_path / "refuse.so"
    source = tmp_path / "refuse.c"
    source.write_text(REFUSING_SHIM, encoding="utf-8")
    subprocess.run([tool("cc"), "-shared", "-fPIC", "-o", str(shim), str(source), "-ldl"], check=True,
                   timeout=scaled(60))
    data = tmp_path / "data.txt"
    data.write_text("hello\n", encoding="utf-8")
    program = tmp_path / "read.agc"
    program.write_text(
        "def main() -> Void\n"
        "  args = System.args()\n"
        "  handle = File.open(args[0]).unwrap!\n"
        "  if args[1] == \"buffer\"\n"
        "    puts(File.read_bytes(handle, 777777).ok?)\n"
        "  else\n"
        "    puts(File.read_bytes(handle, 555555).ok?)\n"
        "  end\n"
        "end\n",
        encoding="utf-8",
    )
    bytecode = compile_agc(program, tmp_path / "read.agcb")

    def read(case):
        return run([*vm_command(), "--", bytecode, str(data), case], env=vm_environment({"LD_PRELOAD": str(shim)}),
                   timeout=scaled(60))

    result = read("buffer")
    # A read that succeeds never met the preloaded malloc: a skip locally, a failure in CI. Without the fix the read
    # gives an error, `false`.
    require((result.code, result.stdout) != (0, "true\n"), "LD_PRELOAD did not replace malloc: %r" % (result,))
    assert (result.code, result.stdout, result.stderr) == (70, "", "agentica: out of memory\n")
    result = read("call")
    assert (result.code, result.stdout) == (0, "false\n"), result


RALLIES = """\
struct Pair
  ping: Channel[Int]
  pong: Channel[Int]
end

def echo(p: Pair) -> Int
  n = 0
  while n >= 0
    case p.ping.recv(2000)
      ok(v) ->
        _ = p.pong.send(v + 1, 2000)
        n += 1
      error(_) -> return -1
    end
  end
  return n
end

def play(p: Pair) -> Int
  i = 0
  while i >= 0
    _ = p.ping.send(i, 2000)
    case p.pong.recv(2000)
      ok(v) -> i = v
      error(_) -> return -1
    end
  end
  return i
end

def pair() -> Pair
  p = Pair(ping: Channel.new(1), pong: Channel.new(1))
  _ = Task.spawn(&echo, p)
  return p
end

def rally(k: Int) -> Result[Int]
  return ok(play(pair()))
end

def doomed(k: Int) -> Result[Int]
  (1..3).to_a.each do |_|
    _ = Task.spawn(&play, pair())
  end
  Task.sleep(20)
  return ok(10 / (k - k))
end

def main() -> Void
  results = Task.map((1..8).to_a, 8, 50, &rally)
  timed = 0
  for r in results
    if !r.ok?
      timed += 1
    end
  end
  puts(timed)
  case Task.await(Task.spawn(&doomed, 1))
    ok(_) -> puts("ok")
    error(_) -> puts("crashed")
  end
  while Task.pending_count() > 0
    Task.sleep(1)
  end
  puts(Task.pending_count())
end
"""


@RACE
def test_tasks_that_wake_each_other_end_when_cancelled_from_any_scheduler(tmp_path, repeats):
    # Pairs of tasks wake each other for ever, so most of the time one of each pair waits in the runnext slot of the
    # scheduler that woke it (§16.9, "Wakes between schedulers"). Task.map cancels eight such pairs at their deadline
    # and a crashing owner cancels three more, from whichever scheduler runs the canceller: every task ends (the pending
    # count reaches 0) and the run exits normally. A task cancelled on another scheduler finishes its turn first, so an
    # item that starts only after its deadline (a loaded machine) may spawn its echo after the cancel; that echo starts
    # cancelled (#392). The waits keep a 2 s deadline as a bound.
    bytecode = program(tmp_path, "rallies", RALLIES)
    for _ in range(repeats):
        result = vm(bytecode)
        assert (result.code, result.stdout) == (0, "8\ncrashed\n0\n")
        assert result.stderr.count("RUNTIME-DIVISION-BY-ZERO") == 1


SPAWNS_AFTER_CANCEL = """\
def sleeper(k: Int) -> Int
  %s
  return k
end

def spawner(k: Int) -> Result[Int]
  n = 0
  while n >= 0
    i = 0
    while i < 150
      i += 1
    end
    %s
    n += 1
  end
  return ok(n)
end

def main() -> Void
  IO.inspect(Task.map([1, 2, 3], 3, 20, &spawner))
  tries = 0
  while Task.pending_count() > 0 && tries < 300
    Task.sleep(10)
    tries += 1
  end
  puts(Task.pending_count())
end
"""


# The child sleeps and is left alone, or returns at once and is awaited: the await of a child that started cancelled
# fails in the cancelled task's last turn, which then ends as cancelled, not as a crash.
SPAWN_FORMS = {"spawn": ("Task.sleep(30000)", "Task.spawn(&sleeper, n)"),
               "await": ("", "Task.await(Task.spawn(&sleeper, n))")}


@RACE
@pytest.mark.parametrize("form", sorted(SPAWN_FORMS))
def test_a_task_cancelled_on_another_scheduler_spawns_only_cancelled_children(tmp_path, repeats, form):
    # Three items spawn a sleeper every few hundred steps, so they run nearly all the time (few children wait ahead of
    # them in the queue), and when Task.map cancels them at their 20 ms deadline one is almost always in a turn on another
    # scheduler, which it finishes before the cancel takes effect (§10.2.3). The sleepers spawned in that last turn,
    # after the cancel walk over the item's children, start cancelled (#392): no task is left. Before, they slept their
    # 30 s and the pending count stayed above 0 (the race was hit in 20 of 20 traced runs). In the await form the
    # task then failed with RUNTIME-TASK-CANCELLED as a crash, and the run exited 1.
    bytecode = program(tmp_path, "spawns_after_cancel", SPAWNS_AFTER_CANCEL % SPAWN_FORMS[form])
    for _ in range(repeats):
        result = vm(bytecode)
        timed_out = ", ".join(['error("task: timed out", kind: "task.timeout")'] * 3)
        assert (result.code, result.stdout) == (0, "[%s]\n0\n" % timed_out), result.stderr


CRASH = """\
def bad(n: Int) -> Int
  return 10 / (n - n)
end

def spinner(n: Int) -> Int
  i = 0
  while i < n
    i = i + 1
  end
  return i
end

def main() -> Void
  spin = Task.spawn(&spinner, 3000000)
  (1..20).to_a.each do |k|
    Task.spawn(&bad, k)
  end
  puts(Task.await(spin))
  puts(bad(0))
end
"""


@RACE
def test_crashes_on_several_schedulers_then_a_fatal_one_in_main(tmp_path, repeats):
    bytecode = program(tmp_path, "crash", CRASH)
    for _ in range(repeats):
        result = vm(bytecode, "--json")
        seen = diff.outcome((result.code, result.stdout, result.stderr))
        assert seen[:2] == (1, "3000000\n"), result
        assert seen[3] == "RUNTIME-DIVISION-BY-ZERO", result


CONSTANTS = """\
TABLE = (1..100).to_a.map do |k|
  k * 3
end
NAME = "multi" + "core"

def read(k: Int) -> Int
  return TABLE[k] + NAME.size
end

def main() -> Void
  tasks = (0..99).to_a.map do |k|
    Task.spawn(&read, k)
  end
  sum = 0
  for t in tasks
    sum = sum + Task.await(t)
  end
  puts(sum)
end
"""


@RACE
def test_module_constants_are_written_before_other_schedulers_run(tmp_path, repeats):
    bytecode = program(tmp_path, "constants", CONSTANTS)
    for _ in range(repeats):
        result = vm(bytecode)
        assert (result.code, result.stdout, result.stderr) == (0, "%d\n" % (3 * 5050 + 900), "")


READERS = """\
def reader(n: Int) -> Int
  count = 0
  while true
    case IO.gets()
      ok(_) -> count = count + 1
      error(_) -> break
    end
  end
  return count
end

def main() -> Void
  a = Task.spawn(&reader, 0)
  b = Task.spawn(&reader, 1)
  puts(Task.await(a) + Task.await(b))
end
"""


@RACE
def test_two_tasks_share_standard_input_line_by_line(tmp_path, repeats):
    bytecode = program(tmp_path, "readers", READERS)
    text = "".join("line %d\n" % k for k in range(5000))
    for _ in range(repeats):
        result = vm(bytecode, stdin=text)
        assert (result.code, result.stdout, result.stderr) == (0, "5000\n", "")


@host_only(fcntl is None, "the blocking flag of a descriptor (fcntl O_NONBLOCK) exists on POSIX only")
def test_a_socket_as_standard_input_keeps_its_blocking_flag_for_the_parent(tmp_path):
    bytecode = program(tmp_path, "sock", "def main() -> Void\n  IO.inspect(IO.gets())\nend\n")
    ours, theirs = socket.socketpair()
    try:
        process = subprocess.Popen([*vm_command(), *FLAGS, "--", bytecode], stdin=theirs.fileno(),
                                   stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                   env=vm_environment(), text=True)
        try:
            ours.sendall(b"hello\n")
            out, err = process.communicate(timeout=30)
        finally:
            if process.poll() is None:
                process.kill()
                process.wait()
        blocking = not fcntl.fcntl(theirs.fileno(), fcntl.F_GETFL) & os.O_NONBLOCK
    finally:
        ours.close()
        theirs.close()
    assert (process.returncode, out, err, blocking) == (0, 'ok("hello")\n', "", True)


FIFO = """\
def main() -> Void
  input = Result.unwrap!(File.open(System.args()[0], "read", 10000))
  count = 0
  while true
    case File.read_line(input, 10000)
      ok(_) -> count = count + 1
      error(_) -> break
    end
  end
  _ = File.close(input, 10000)
  puts(count)
  case File.read_text(System.args()[1], 10000)
    ok(text) -> puts(text.size)
    error(e) -> puts(e)
  end
  IO.inspect(File.read_line(Result.unwrap!(File.open(System.args()[2], "read", 10000)), 200))
end
"""


@host_only(not hasattr(os, "mkfifo"), "Windows has no FIFO files")
@RACE
def test_fifos_are_read_through_the_io_thread(tmp_path, repeats):
    bytecode = program(tmp_path, "fifo", FIFO)
    for k in range(repeats):
        lines, whole, stuck = (tmp_path / ("%s-%d" % (name, k)) for name in ("lines", "whole", "stuck"))
        for path in (lines, whole, stuck):
            os.mkfifo(path)

        def feed(path, text):
            with open(path, "w", encoding="utf-8") as f:
                f.write(text)

        writers = [threading.Thread(target=feed, args=(lines, "".join("row %d\n" % n for n in range(3000)))),
                   threading.Thread(target=feed, args=(whole, "y" * 100000))]
        for w in writers:
            w.start()
        # Held open for reading and writing: the last read waits and times out on the poller.
        held = os.open(stuck, os.O_RDWR)
        try:
            result = vm(bytecode, args=(str(lines), str(whole), str(stuck)))
        finally:
            os.close(held)
            for w in writers:
                w.join()
        assert (result.code, result.stdout, result.stderr) == (
            0, "3000\n100000\nerror(\"filesystem: operation timed out\", kind: \"io.timeout\")\n", "")


BLOCKED = """\
def blocked(path: String) -> Result[String]
  input = try File.open(path, "read", 10000)
  return File.read_line(input, %(per_call)d)
end

def main() -> Void
  paths = [System.args()[0], System.args()[0], System.args()[0], System.args()[0], System.args()[0],
    System.args()[0], System.args()[0], System.args()[0]]
  results = Task.map(paths, 8, 100, &blocked)
  failed = 0
  for r in results
    if !r.ok?
      failed = failed + 1
    end
  end
  puts(failed)
  Task.sleep(%(settle)d)
  puts(Task.pending_count())
  IO.inspect(File.read_line(Result.unwrap!(File.open(System.args()[0], "read", 10000)), 50))
end
"""


@host_only(not hasattr(os, "mkfifo"), "Windows has no FIFO files")
@pytest.mark.parametrize("per_call_ms", [60000, 300], ids=["deadline-never", "deadline-after-cancel"])
@RACE
def test_task_map_cancels_tasks_blocked_on_a_fifo(tmp_path, repeats, per_call_ms):
    # Eight tasks wait in File.read_line on a FIFO that is held open and never written; Task.map's limit of 100 ms
    # cancels them from whichever scheduler runs the caller, so each job is detached by a scheduler (a DETACH request).
    # With a per-call deadline of 300 ms the deadline then passes after the detach. Every task ends, nothing is left
    # pending, and the FIFO still works afterwards.
    settle = 2 * per_call_ms if per_call_ms < 1000 else 50
    bytecode = program(tmp_path, "blocked", BLOCKED % {"per_call": per_call_ms, "settle": settle})
    for k in range(repeats):
        fifo = tmp_path / ("blocked-%d" % k)
        os.mkfifo(fifo)
        held = os.open(fifo, os.O_RDWR)
        try:
            result = vm(bytecode, args=(str(fifo),))
        finally:
            os.close(held)
        assert (result.code, result.stdout, result.stderr) == (
            0, "8\n0\nerror(\"filesystem: operation timed out\", kind: \"io.timeout\")\n", "")


# Task.spawn_link: a crash reaches the linked task whichever scheduler runs it, in a turn or parked, and counts once.
LINK_PAIRS = """\
def boom(n: Int) -> Int
  Task.sleep(n %% 3)
  10 / 0
end

def busy(n: Int) -> Result[Int]
  _ = Task.spawn_link(&boom, n)
  total = 0
  for i in 1..200000
    total += i %% 7
  end
  Task.sleep(5000)
  ok(total)
end

def main() -> Void
  tasks = (1..%(pairs)d).map do |n| Task.spawn(&busy, n) end
  puts(tasks.count do |t| !Task.await(t).ok? end)
  puts(Task.pending_count())
end
"""


@RACE
def test_linked_crashes_reach_parents_in_a_turn_or_parked_and_print_once(tmp_path, repeats):
    # Each parent spins for a while, so the crash of its child reaches it in a turn on another scheduler or after it
    # parks (the commit race of the end of a turn); every parent ends crashed, and one notice is printed per crash.
    pairs = 24
    bytecode = program(tmp_path, "link-pairs", LINK_PAIRS % {"pairs": pairs})
    for _ in range(repeats):
        result = vm(bytecode)
        assert (result.code, result.stdout) == (0, "%d\n0\n" % pairs)
        assert result.stderr.count("error[RUNTIME-DIVISION-BY-ZERO] in a task") == pairs


# Task.link and Task.unlink against a crash on another scheduler: each watcher links to a crasher, and every other one
# unlinks at once; the crashers crash together once every watcher is ready, while the watchers spin or wait parked.
# A watcher that kept its link waits for nothing but the crash, one that unlinked returns, and each crash prints once.
LINK_LIVE = """\
struct Watch
  target: Task[Result[Int]]
  keep: Bool
  ready: Channel[Int]
  never: Channel[Int]
end

def boom(go: Channel[Int]) -> Result[Int]
  n = go.recv(5000).unwrap!
  Task.sleep(n %% 3)
  ok(10 / 0)
end

def watch(w: Watch) -> Result[Int]
  Task.link(w.target)
  if !w.keep
    Task.unlink(w.target)
  end
  _ = w.ready.send(1, 5000)
  total = 0
  for i in 1..100000
    total += i %% 7
  end
  if w.keep
    _ = w.never.recv(20000).unwrap!
  end
  ok(total)
end

def main() -> Void
  go: Channel[Int] = Channel.new(%(pairs)d)
  crashers = (1..%(pairs)d).map do |_n| Task.spawn(&boom, go) end
  ready: Channel[Int] = Channel.new(%(pairs)d)
  never: Channel[Int] = Channel.new(1)
  watchers = (0...crashers.size).map do |i|
    Task.spawn(&watch, Watch(target: crashers[i], keep: i %% 2 == 0, ready: ready, never: never))
  end
  (1..%(pairs)d).each do |_n| _ = ready.recv(5000).unwrap! end
  (1..%(pairs)d).each do |n| _ = go.send(n, 1000) end
  kept = 0
  released = 0
  for i in 0...watchers.size
    if Task.await(watchers[i]).ok?
      if i %% 2 == 0
        kept += 1
      else
        released += 1
      end
    end
    _ = Task.await(crashers[i])
  end
  puts(kept)
  puts(released)
  puts(Task.pending_count())
end
"""


@RACE
def test_live_links_and_unlinks_race_crashes_and_print_once(tmp_path, repeats):
    pairs = 24
    bytecode = program(tmp_path, "link-live", LINK_LIVE % {"pairs": pairs})
    for _ in range(repeats):
        result = vm(bytecode)
        assert (result.code, result.stdout) == (0, "0\n%d\n0\n" % (pairs // 2)), result.stderr[-2000:]
        assert result.stderr.count("error[RUNTIME-DIVISION-BY-ZERO] in a task") == pairs
        assert result.stderr.count("error[") == pairs


# Task.trap_exit: a supervisor traps the ends of the workers it linked while they crash or return on other schedulers,
# in its turn or while it waits; it gets one notice per worker, is never failed, and the trapped crashes are observed.
TRAP_WORKERS = """\
enum Msg
  Down(TaskDown)
end

def work(n: Int) -> Int
  Task.sleep(n %% 3)
  total = 0
  for i in 1..20000
    total += i %% 7
  end
  if n %% 2 == 0
    total / 0
  else
    total
  end
end

def start(n: Int) -> Task[Int]
  return Task.spawn_link(&work, n) if n %% 3 != 0

  t = Task.spawn(&work, n)
  Task.link(t)
  t
end

def main() -> Void
  inbox: Channel[Msg] = Channel.new(%(workers)d)
  Task.trap_exit(inbox) do |down| Msg.Down(down) end
  workers = (1..%(workers)d).map(&start)
  crashed = 0
  for _n in 1..workers.size
    case inbox.recv(20000).unwrap!
      Msg.Down(down) ->
        if down.reason == TaskExit.Crashed
          crashed += 1
        end
    end
  end
  puts(crashed)
  puts(inbox.recv(200).ok?)
  puts(Task.unobserved_crash().ok?)
end
"""


@RACE
def test_a_trapping_supervisor_gets_one_notice_per_worker_and_survives(tmp_path, repeats):
    workers = 24
    bytecode = program(tmp_path, "trap-workers", TRAP_WORKERS % {"workers": workers})
    for _ in range(repeats):
        result = vm(bytecode)
        assert (result.code, result.stdout) == (0, "%d\nfalse\nfalse\n" % (workers // 2)), result.stderr[-2000:]
        assert result.stderr.count("error[") == workers // 2


TRAP_CANCELLED_CHILD = """\
enum Msg
  Down(TaskDown)
end

def spin(n: Int) -> Int
  total = 0
  for i in 1..n
    total += i % 7
  end
  total
end

def child(ready: Channel[String]) -> Int
  inbox: Channel[Msg] = Channel.new(4)
  Task.trap_exit(inbox) do |down| Msg.Down(down) end
  _ = ready.send("trapping", 1000)
  spin(3000000)
end

def parent(ready: Channel[String]) -> Int
  kid = Task.spawn_link(&child, ready)
  _ = ready.recv(5000)
  Task.cancel(kid)
  10 / 0
end

def main() -> Void
  ready: Channel[String] = Channel.new(1)
  _top = Task.spawn(&parent, ready)
  Task.sleep(300)
  puts(Task.unobserved_crash().ok?)
  puts(Task.pending_count())
end
"""


# The child is cancelled while it runs on another scheduler; before the fix its notice observed the crash about one run
# in three.
@RACE
def test_a_cancelled_trapping_child_does_not_observe_its_parents_crash(tmp_path, repeats):
    bytecode = program(tmp_path, "trap-cancelled", TRAP_CANCELLED_CHILD)
    for _ in range(6 * repeats):
        result = vm(bytecode)
        assert result.stdout == "true\n0\n", result.stderr[-2000:]


LINK_MAIN_IN_PRELUDE = """\
def boom() -> Int
  Task.sleep(200)
  10 / 0
end

def main() -> Void
  _child = Task.spawn_link(&boom)
  _ = File.open(System.args()[0], "read", 60000) do |file| File.read_line(file, 60000) end
end
"""


@host_only(not hasattr(os, "mkfifo"), "Windows has no FIFO files")
def test_a_crash_that_reaches_main_in_a_prelude_call_keeps_the_place_of_the_crash(tmp_path):
    # main waits inside the block of File.open, a prelude function: the failure it gets from the link reports where
    # the child crashed (the place of the first notice), not the call that main was in.
    fifo = tmp_path / "held"
    os.mkfifo(fifo)
    held = os.open(fifo, os.O_RDWR)
    try:
        result = vm(program(tmp_path, "link-prelude", LINK_MAIN_IN_PRELUDE), args=(str(fifo),))
    finally:
        os.close(held)
    places = re.findall(r"(\S+:\d+:\d+) error\[RUNTIME-DIVISION-BY-ZERO\]", result.stderr)
    assert result.code == 1 and len(places) == 2 and places[0] == places[1]


# Processes, the child channel and the Test protocol run on several schedulers: every libuv step is a request to the
# I/O thread, which owns each child's handles and buffers (§16.9). The children are Python programs; those that print
# their process id, watch another one end, read the child channel or record themselves are modes of CHILD, and a
# program gets the interpreter, its flags and CHILD as its first three arguments (CHILD_ARGS). CHILD needs neither the
# environment nor site-packages (-I -S), and starts faster without them. It runs on the base interpreter of a venv: on
# Windows a venv's python.exe is a launcher that starts the interpreter and only then puts it in a job that ends it
# with the launcher, so a launcher that the end of a run kills in between leaves the interpreter running.
CHILD = str(FIXTURES / "multicore-child.py")
CHILD_ARGS = (getattr(sys, "_base_executable", PYTHON), "-IS", CHILD)
# The stop of a run: SIGTERM on POSIX, where the run dies by it; Ctrl+Break on Windows, which only a VM in a new process
# group takes (tests/test_windows_console_stop.py), and the run ends with 128 + SIGBREAK (21).
STOP_SIGNAL = signal.CTRL_BREAK_EVENT if WINDOWS else signal.SIGTERM
STOP_STATUS = 128 + 21 if WINDOWS else -signal.SIGTERM
NEW_GROUP = {"creationflags": subprocess.CREATE_NEW_PROCESS_GROUP} if WINDOWS else {}
STOP_MODE = pytest.param("signal", marks=skip_if(UNDER_WINE, SKIP_HARNESS, "Wine has no console to break"))
MULTICORE_CHILDREN = {"AGENTICA_SCHEDULERS": SCHEDULERS}

PROC_FAN = r"""def echo(n: Int) -> String
  first = "import sys; x = sys.stdin.readline().strip(); print('got-' + x, flush=True); "
  script = first + "sys.stderr.write('err-' + x + '\\n'); sys.exit(7)"
  p = Process.spawn_captured(System.args()[0], ["-c", script], Process.Options(timeout_ms: 20000)).unwrap!
  sent = Process.send(p, "#{n}\n", 20000)
  line = Process.read_line(p, 20000)
  status = Process.wait(p, 20000)
  out = Process.output(p, 20000).unwrap!
  Process.close(p)
  return "#{sent} #{line} #{status} #{out.stderr.strip()}"
end

def plain(n: Int) -> String
  p = Process.spawn(System.args()[0], ["-c", "import sys; sys.exit(#{n})"], Process.Options(timeout_ms: 20000)).unwrap!
  status = Process.wait(p, 20000)
  Process.close(p)
  return "#{status}"
end

def main() -> Void
  tasks = (1..8).to_a.map do |k|
    Task.spawn(&echo, k)
  end
  plains = (1..8).to_a.map do |k|
    Task.spawn(&plain, k)
  end
  for t in tasks
    puts(Task.await(t))
  end
  for t in plains
    puts(Task.await(t))
  end
end
"""


@RACE
def test_children_of_tasks_on_several_schedulers_send_read_wait_and_close(tmp_path, repeats):
    # Sixteen tasks each run a child: a captured one is sent a line and read, waited for, its stderr kept, and closed;
    # a plain one is waited for. Every result is the one of a single scheduler.
    bytecode = program(tmp_path, "proc_fan", PROC_FAN)
    expected = "".join('ok() ok("got-%d") ok(7) err-%d\n' % (k, k) for k in range(1, 9))
    expected += "".join("ok(%d)\n" % k for k in range(1, 9))
    for _ in range(repeats):
        result = vm(bytecode, args=(PYTHON,), timeout=120)
        assert (result.code, result.stdout, result.stderr) == (0, expected, "")


PROC_CANCEL = r"""def big() -> String
  text = "abcdefgh"
  round = 0
  while round < 17
    text = text + text
    round = round + 1
  end
  return text
end

def reader(p: Process) -> Result[String]
  return Process.read_line(p, 60000)
end

def waiter(p: Process) -> Result[Int]
  return Process.wait(p, 60000)
end

def sender(p: Process) -> Result[Void]
  return Process.send(p, big(), 60000)
end

def watch(pid: String) -> Process
  args = System.args()
  return Process.spawn(args[0], [args[1], args[2], "watch", pid], Process.Options(timeout_ms: 5000)).unwrap!
end

def main() -> Void
  args = System.args()
  p = Process.spawn_captured(args[0], [args[1], args[2], "quiet"], Process.Options(timeout_ms: 5000)).unwrap!
  r = Task.spawn(&reader, p)
  w = Task.spawn(&waiter, p)
  s = Task.spawn(&sender, p)
  Task.sleep(50)
  Task.cancel(r)
  Task.cancel(w)
  Task.cancel(s)
  IO.inspect(Task.await(r))
  IO.inspect(Task.await(w))
  IO.inspect(Task.await(s))
  IO.inspect(Process.read_line(p, 100))
  Process.close(p)
  IO.inspect(Process.wait(p, 100))
  owned = Process.spawn(args[0], [args[1], args[2], "sleep"], Process.Options(timeout_ms: 5000)).unwrap!
  pid = Process.read_line(owned, 20000).unwrap!
  o = Task.spawn_owning(&reader, owned)
  Task.sleep(20)
  Task.cancel(o)
  IO.inspect(Task.await(o))
  IO.inspect(Process.read_line(watch(pid), 20000))
end
"""


@RACE
def test_process_waits_cancelled_from_other_schedulers_end_and_the_owner_kills_its_child(tmp_path, repeats):
    # A read, a wait and a 1 MiB send that the child never reads are parked on one child and cancelled from main:
    # each task ends cancelled. The read keeps the reader lock until its job ends, so main's read times out on it; the
    # close ends every job and the run. A task that owns a child is cancelled: its end kills the child.
    bytecode = program(tmp_path, "proc_cancel", PROC_CANCEL)
    expected = ['error("task: cancelled", kind: "task.cancelled")'] * 3 + ['error("process: operation timed out", kind: "process.timeout")',
                                                    'error("process: process is closed", kind: "process.closed")', 'error("task: cancelled", kind: "task.cancelled")',
                                                    'ok("gone")']
    for _ in range(repeats):
        result = vm(bytecode, args=CHILD_ARGS, timeout=60)
        assert (result.code, result.stdout.splitlines(), result.stderr) == (0, expected, "")


PROC_DEADLINE = r"""def main() -> Void
  args = System.args()
  waits: Map[String, Int] = {}
  reads: Map[String, Int] = {}
  k = 0
  while k < 16
    pause = "0.0#{2 + k % 4}"
    p = Process.spawn(args[0], [args[1], args[2].replace("PAUSE", pause)], Process.Options(timeout_ms: 5000)).unwrap!
    got = "#{Process.wait(p, 30)}"
    waits = waits.put(got, waits.get(got, 0) + 1)
    Process.close(p)
    q = Process.spawn_captured(args[0], [args[1], args[3].replace("PAUSE", pause)], Process.Options(timeout_ms: 5000)).unwrap!
    line = "#{Process.read_line(q, 30)}"
    if line != "ok(\"hi\")"
      line = "#{line} then #{Process.read_line(q, 1000)}"
    end
    reads = reads.put(line, reads.get(line, 0) + 1)
    Process.close(q)
    k = k + 1
  end
  for key in waits.keys
    puts(key)
  end
  puts("--")
  for key in reads.keys
    puts(key)
  end
end
"""


# The children of PROC_DEADLINE: sh where there is one, so they start at once and the race is close; Python on Windows.
DEADLINE_CHILDREN = ((PYTHON, "-c", "import sys, time; time.sleep(PAUSE); sys.exit(4)",
                      "import time; time.sleep(PAUSE); print('hi', flush=True)") if WINDOWS else
                     ("sh", "-c", "sleep PAUSE; exit 4", "sleep PAUSE; echo hi"))


@RACE
def test_process_exits_and_lines_that_race_a_deadline_give_the_result_or_the_timeout(tmp_path, repeats):
    # A wait whose 30 ms deadline races the exit of a child that sleeps 20 to 50 ms: the status or the timeout (a wait
    # that times out leaves the child as it is). A read that races a line the same way: the line, or the timeout,
    # which closes the child, so the next read finds it closed; never the timeout and then the line. On Windows the
    # Python children take 50 ms or more to start, so there the case covers only the timeout branch.
    bytecode = program(tmp_path, "proc_deadline", PROC_DEADLINE)
    waits = {"ok(4)", 'error("process: operation timed out", kind: "process.timeout")'}
    reads = {'ok("hi")', 'error("process: operation timed out", kind: "process.timeout") then error("process: process is closed", kind: "process.closed")'}
    for _ in range(repeats):
        result = vm(bytecode, args=DEADLINE_CHILDREN, timeout=60)
        assert (result.code, result.stderr) == (0, "")
        first, second = result.stdout.split("--\n")
        assert set(first.splitlines()) <= waits and set(second.splitlines()) <= reads, result.stdout


PROC_STOP = r"""def read(p: Process) -> Result[String]
  return Process.read_line(p, 60000)
end

def wait(p: Process) -> Result[Int]
  return Process.wait(p, 60000)
end

def leave(code: Int) -> Int
  Task.sleep(50)
  System.exit(code)
  return code
end

def main() -> Void
  args = System.args()
  plain = Process.spawn(args[0], [args[1], args[2], "sleep"], Process.Options(timeout_ms: 5000)).unwrap!
  captured = Process.spawn_captured(args[0], [args[1], args[2], "sleep"], Process.Options(timeout_ms: 5000)).unwrap!
  pids = "#{Process.read_line(plain, 20000).unwrap!} #{Process.read_line(captured, 20000).unwrap!}"
  Task.spawn(&read, plain)
  Task.spawn(&wait, captured)
  puts(pids)
  IO.flush()
  if args[3] == "exit"
    Task.spawn(&leave, 3)
  end
  Task.sleep(60000)
end
"""


@pytest.mark.parametrize("mode", [STOP_MODE, "exit"])
def test_a_stop_signal_or_an_exit_kills_the_children_of_a_run_on_several_schedulers(tmp_path, mode):
    # A plain and a captured child, each with a task parked on it; the run gets SIGTERM (Ctrl+Break on Windows), or a
    # task calls System.exit(3) on its scheduler. The run ends with the signal or 3, and both children are gone.
    bytecode = program(tmp_path, "proc_stop", PROC_STOP)
    process = subprocess.Popen([*vm_command(), *FLAGS, "--", bytecode, *CHILD_ARGS, mode], stdin=subprocess.DEVNULL,
                               stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=vm_environment(),
                               text=True, **NEW_GROUP)
    pids = []
    try:
        pids = [Pid(word) for word in process.stdout.readline().split()]
        assert len(pids) == 2
        if mode == "signal":
            process.send_signal(STOP_SIGNAL)
        out, err = process.communicate(timeout=30)
        code = STOP_STATUS if mode == "signal" else 3
        assert (process.returncode, out, err) == (code, "", "")
        assert wait_until(lambda: not any(process_alive(pid) for pid in pids), timeout=10)
    finally:
        if process.poll() is None:
            process.kill()
            process.wait()
        for pid in pids:
            kill_process(pid)


PROC_CHANNEL = r"""struct Batch
  p: Process
  from: Int
end

def reply(line: String) -> Result[Void]
  return Process.parent_send("echo:" + line + "\n", 5000)
end

def child() -> Void
  replies: List[Task[Result[Void]]] = []
  line = Process.parent_read_line(5000)
  while line.ok?
    replies = replies.push(Task.spawn(&reply, line.unwrap!))
    line = Process.parent_read_line(5000)
  end
  for t in replies
    Task.await(t).unwrap!
  end
  Process.parent_send("end:#{line.message}\n", 5000).unwrap!
end

def send_batch(b: Batch) -> Result[Void]
  k = 0
  while k < 25
    try Process.channel_send(b.p, "#{b.from + k}\n", 5000)
    k = k + 1
  end
  return ok()
end

def parent(binary: String, bytecode: String) -> Void
  p = Process.spawn_channel(binary, ["run", "--", bytecode, binary, bytecode, "child"], Process.Options(timeout_ms: 5000)).unwrap!
  senders = [0, 100, 200, 300].map do |from|
    Task.spawn(&send_batch, Batch(p: p, from: from))
  end
  got: List[String] = []
  k = 0
  while k < 100
    got = got.push(Process.channel_read_line(p, 5000).unwrap!)
    k = k + 1
  end
  for t in senders
    Task.await(t).unwrap!
  end
  IO.inspect(Process.channel_close(p, 5000))
  puts(got.sort.join(","))
  IO.inspect(Process.channel_read_line(p, 5000))
  IO.inspect(Process.channel_read_line(p, 5000))
  IO.inspect(Process.wait(p, 5000))
  Process.close(p)
end

def main() -> Void
  args = System.args()
  if args.size == 3 && args[2] == "child"
    child()
  else
    parent(args[0], args[1])
  end
end
"""


@RACE
def test_the_child_channel_between_two_runs_on_several_schedulers(tmp_path, repeats):
    # The parent and its child both run on four schedulers. Four parent tasks send 100 lines on the channel while main
    # reads the replies; the child answers each line from a task of its own (Process.parent_send from several
    # schedulers). The parent closes its side, the child reads the end, says so and exits 0.
    bytecode = program(tmp_path, "proc_channel", PROC_CHANNEL)
    replies = ",".join(sorted("echo:%d" % (base + k) for base in (0, 100, 200, 300) for k in range(25)))
    expected = "ok()\n%s\nok(\"end:process: end of input\")\nerror(\"process: end of input\", kind: \"process.eof\")\nok(0)\n" % replies
    for _ in range(repeats):
        result = vm(bytecode, args=(vm_command()[0], bytecode), env=MULTICORE_CHILDREN, timeout=60)
        assert (result.code, result.stdout, result.stderr) == (0, expected, "")


PROC_CLOSE_CANCEL = r"""def closer(p: Process) -> Void
  _ = Process.send(p, "closing\n", 5000)
  Process.close(p)
end

def parent(p: Process) -> Result[Int]
  Task.spawn_owning(&closer, p)
  _ = Process.read_line(p, 5000)
  return ok(10 / (List.size(System.args()) - 3))
end

def main() -> Void
  args = System.args()
  p = Process.spawn(args[0], [args[1], args[2], "cat"], Process.Options(timeout_ms: 5000)).unwrap!
  pid = Process.read_line(p, 20000).unwrap!
  t = Task.spawn_owning(&parent, p)
  puts(Task.await(t).ok?)
  watcher = Process.spawn(args[0], [args[1], args[2], "watch", pid], Process.Options(timeout_ms: 5000)).unwrap!
  IO.inspect(Process.read_line(watcher, 20000))
  puts(Task.pending_count())
end
"""


@RACE
def test_a_crash_cancels_a_task_inside_process_close_on_another_scheduler(tmp_path, repeats):
    # process-close-cancel without its yield: the closer sends a line to `cat` and then closes the child it owns; the
    # parent crashes once the echo (or the closed error) comes back, so its cancel reaches the closer around or inside
    # Process.close. The closer prints nothing, so every order gives the same output: the child is gone and no task is
    # left.
    bytecode = program(tmp_path, "proc_close_cancel", PROC_CLOSE_CANCEL)
    for _ in range(repeats):
        result = vm(bytecode, args=CHILD_ARGS, timeout=60)
        assert (result.code, result.stdout) == (0, 'false\nok("gone")\n0\n')
        assert "RUNTIME-DIVISION-BY-ZERO" in result.stderr


# The child (CHILD's channel mode) reads one byte of the channel, then says so on stdout: the sender's 1 MB write has
# begun and the rest of it stays parked, since the child reads no more.
PROC_CHANNEL_CLOSE = r"""def reader(p: Process) -> String
  return Process.channel_read_line(p, 60000).inspect
end

def sender(p: Process) -> String
  chunk = List.repeat("x", 1048000).join("")
  sent = Process.channel_send(p, chunk, 60000)
  while sent.ok?
    sent = Process.channel_send(p, chunk, 60000)
  end
  return sent.inspect
end

def holder(p: Process) -> Result[Int]
  Task.spawn(&reader, p)
  Task.spawn(&sender, p)
  started = Process.read_line(p, 30000).unwrap!
  return ok(10 / (List.size(System.args()) - 3) + started.length)
end

def main() -> Void
  args = System.args()
  p = Process.spawn_channel(args[0], [args[1], args[2], "channel"], Process.Options(timeout_ms: 5000)).unwrap!
  r = Task.spawn(&reader, p)
  s = Task.spawn(&sender, p)
  puts(Process.read_line(p, 30000).unwrap!)
  Process.close(p)
  puts(Task.await(r))
  puts(Task.await(s))
  q = Process.spawn_channel(args[0], [args[1], args[2], "channel"], Process.Options(timeout_ms: 5000)).unwrap!
  t = Task.spawn_owning(&holder, q)
  puts(Task.await(t).ok?)
  Process.close(q)
  while Task.pending_count() > 0
    Task.sleep(1)
  end
  puts(Task.pending_count())
end
"""


@RACE
def test_a_close_ends_channel_calls_parked_on_other_schedulers(tmp_path, repeats):
    # process-channel-close without its 100 ms sleeps: main closes the child once the child has read the first byte of
    # the sender's 1 MB write, so the send is parked; the read is parked or not yet made (then the process is closed
    # already). The owner of a second child crashes at the same point: its tasks end and nothing is left. A cancel
    # that reaches a task on another scheduler lands a little later, so main waits for the count to reach 0; a task
    # left behind hangs the run until the timeout.
    bytecode = program(tmp_path, "proc_channel_close", PROC_CHANNEL_CLOSE)
    reads = {'error("process: channel is closed", kind: "process.closed")', 'error("process: process is closed", kind: "process.closed")'}
    for _ in range(repeats):
        result = vm(bytecode, args=CHILD_ARGS, timeout=60)
        assert result.code == 0, result.stderr
        started, read, send, crashed, pending = result.stdout.splitlines()
        assert (started, send, crashed, pending) == ("started", 'error("process: channel is closed", kind: "process.closed")', "false", "0")
        assert read in reads
        assert "RUNTIME-DIVISION-BY-ZERO" in result.stderr


# A spawn whose START is still in the I/O thread's inbox when main returns must not start a child after the end of the
# run has reaped the children: nobody would kill it. Each child (CHILD's record mode) writes a growing count to a file
# named by its process id in the folder of its run, for ever.
SPAWN_AT_END = r"""def spawner(dir: String) -> Int
  args = System.args()
  n = 0
  while n < 100000
    _ = Process.spawn(args[0], [args[1], args[2], "record", dir], Process.Options(timeout_ms: 5000))
    n = n + 1
  end
  return n
end

def main() -> Void
  dir = System.args()[3]
  Task.spawn(&spawner, dir)
  Task.spawn(&spawner, dir)
  Task.spawn(&spawner, dir)
  Task.sleep(30)
  puts("done")
end
"""


def recorded_running(folders):
    """The ids of the SPAWN_AT_END children in `folders` that still run: those whose count moves within half a second.
    Not process_alive on the id: Windows soon gives the id of a child that ended to another process."""
    def counts():
        found = {}
        for folder in folders:
            for entry in folder.iterdir():
                try:
                    found[entry.name] = entry.read_text()
                except OSError:
                    found[entry.name] = None  # read while the child rewrites it
        return found

    before = counts()
    time.sleep(0.5)
    after = counts()
    return [Pid(pid) for pid, count in after.items() if before.get(pid) != count]


@HEAVY_RACE
def test_spawns_racing_the_end_of_the_run_leave_no_child_behind(tmp_path, repeats):
    # Three tasks spawn children in a loop while main returns: every child that started is killed by the end of the
    # run, and a spawn still queued then starts none. A child left behind runs for ever, so once its file is there its
    # count keeps moving: each run's children are checked after the run, and all of them again at the end, after a
    # pause that leaves a late child the time to start and record itself.
    bytecode = program(tmp_path, "spawn_at_end", SPAWN_AT_END)
    folders = []
    # The ids that the last check found running: the only ones the cleanup kills, so an id that an unrelated process
    # took over after a recorded child ended is never killed.
    left = []

    def none_left(chosen):
        left[:] = recorded_running(chosen)
        return not left

    try:
        # A run without the fix leaves a child behind about half the time: ten make it near certain.
        for k in range(10 * repeats):
            folder = tmp_path / ("run-%d" % k)
            folder.mkdir()
            folders.append(folder)
            # Not run(): it kills the run's process group at the end, which would hide a child left behind.
            result = subprocess.run([*vm_command(), *FLAGS, "--", bytecode, *CHILD_ARGS, str(folder)],
                                    stdin=subprocess.DEVNULL, capture_output=True, text=True, env=vm_environment(),
                                    timeout=60, check=False)
            assert (result.returncode, result.stdout, result.stderr) == (0, "done\n", "")
            assert wait_until(lambda: none_left(folders[-1:]), timeout=3), left
        # A fixed pause, not a wait for the check to pass: a child that has not recorded itself yet would pass it.
        time.sleep(scaled(2))
        assert none_left(folders), left
    finally:
        for pid in left:
            kill_process(pid)


UNITS = r"""def square(n: Int) -> Int
  return n * n
end

def main() -> Void
  Test.run([
    Test.test("tasks on several schedulers") do
      tasks = (1..8).to_a.map do |k|
        Task.spawn(&square, k)
      end
      total = 0
      for t in tasks
        total = total + Task.await(t)
      end
      Test.eq(total, 204)
    end,
    Test.test("a child process") do
      p = try Process.spawn_captured(PYTHON, ["-c", "print('hi')"], Process.Options(timeout_ms: 20000))
      line = try Process.read_line(p, 5000)
      Process.close(p)
      Test.eq(line, "hi")
    end,
    Test.test("a failing case") do
      Test.eq(1, 2)
    end
  ])
end
"""


def stable(report):
    """The report without what changes from run to run: the durations and the seed."""
    for entry in report["files"]:
        entry.pop("duration_ms", None)
        for scenario in entry["scenarios"]:
            scenario.pop("duration_ms", None)
    report.pop("duration_ms", None)
    report.pop("seed", None)
    return report


def same_report(tmp_path, name, text):
    """`agentica test --json` of the test file TEXT with every VM on one, then four schedulers: both exit 1 with the
    same report, which is returned."""
    source = tmp_path / name
    source.write_text(text, encoding="utf-8")
    command = [vm_command()[0], "test", "--json", str(source)]
    one = run(command, env=vm_environment({"AGENTICA_SCHEDULERS": "1"}))
    several = run(command, env=vm_environment(MULTICORE_CHILDREN))
    assert (several.code, several.stderr) == (one.code, one.stderr) == (1, "")
    report = stable(json.loads(several.stdout))
    assert report == stable(json.loads(one.stdout))
    return report


def test_agentica_test_runs_a_test_file_on_several_schedulers(tmp_path):
    # `agentica test` with every VM on four schedulers: the runner and the test file speak the Test protocol over the
    # parent channel, and the report is the one of a single scheduler.
    report = same_report(tmp_path, "units_test.agc", UNITS.replace("PYTHON", json.dumps(PYTHON)))
    assert [s["status"] for s in report["files"][0]["scenarios"]] == ["passed", "passed", "failed"]


TEST_CRASHES = r"""def divide(n: Int) -> Int
  return 10 / n
end

def hold(ch: Channel[Int]) -> Int
  return 10 / Channel.recv(ch, 60000).unwrap_or(0)
end

def check_in_task(n: Int) -> Result[Void]
  return Test.eq(n, 4)
end

# The test's own task is counted: 1 means every task it spawned has returned or crashed.
def settle() -> Void
  while Task.pending_count() > 1
    Task.sleep(1)
  end
end

def main() -> Void
  Test.run([
    Test.test("two crashes, one reported") do
      Task.spawn(&divide, 0)
      Task.spawn(&divide, 0)
      settle()
      ok()
    end,
    Test.test("a crash fails only this test") do
      Test.eq(divide(0), 1)
    end,
    Test.test("a pending task is stopped") do
      ch: Channel[Int] = Channel.new(1)
      Task.spawn(&hold, ch)
      ok()
    end,
    Test.test("an assertion in a spawned task") do
      _ = Task.await(Task.spawn(&check_in_task, 3))
      ok()
    end,
    Test.test("the crashes were observed") do
      Test.error?(Task.unobserved_crash())
    end
  ])
end
"""


def test_agentica_test_observes_task_crashes_and_leftovers_on_several_schedulers(tmp_path):
    # test-assertions and test-crash-observed without their yields: a test waits for its crashing tasks to end, so
    # the crash is seen on any scheduler; a leftover task waits on a channel, so it is pending when its test returns.
    # The report is the one of a single scheduler.
    scenarios = same_report(tmp_path, "crashes_test.agc", TEST_CRASHES)["files"][0]["scenarios"]
    assert [s["error"] and s["error"]["code"] for s in scenarios] == [
        "RUNTIME-TASK-CRASHED", "RUNTIME-DIVISION-BY-ZERO", "RUNTIME-TEST-PENDING-TASKS", "RUNTIME-TEST-ASSERTION",
        None]


# TCP and TLS run on several schedulers: every step is a request to the I/O thread, which owns each socket (§16.9).
TLS_DIR = str(FIXTURES / "tls")

NET_ECHO = r"""struct Dial
  port: Int
  ca: String
  lines: Int
end

def open(d: Dial) -> Result[TCP.Socket]
  if d.ca == ""
    return TCP.connect("127.0.0.1", d.port, 10000)
  end
  return TLS.connect("localhost", d.port, TLS.client_context(TLS.ClientOptions(ca_file: d.ca)).unwrap!, 10000)
end

def serve(socket: TCP.Socket) -> Int
  count = 0
  line = TCP.read_line(socket, 10000)
  while line.ok?
    TCP.send(socket, line.unwrap! + "\n", 10000).unwrap!
    count = count + 1
    line = TCP.read_line(socket, 10000)
  end
  TCP.close(socket)
  return count
end

def accept_all(listener: TCP.Listener) -> Int
  servers: List[Task[Int]] = []
  socket = TCP.accept(listener, 10000)
  while socket.ok?
    servers = servers.push(Task.spawn_owning(&serve, socket.unwrap!))
    socket = TCP.accept(listener, 10000)
  end
  total = 0
  for t in servers
    total = total + Task.await(t)
  end
  return total
end

def client(d: Dial) -> Int
  socket = open(d).unwrap!
  same = 0
  i = 0
  while i < d.lines
    TCP.send(socket, "#{d.port} #{i}\n", 10000).unwrap!
    if TCP.read_line(socket, 10000).unwrap! == "#{d.port} #{i}"
      same = same + 1
    end
    i = i + 1
  end
  TCP.close(socket)
  return same
end

def main() -> Void
  args = System.args()
  clients = args[0].to_i!
  lines = args[1].to_i!
  dir = ""
  ca = ""
  listener = TCP.listen("127.0.0.1", 0).unwrap!
  if args.size > 2
    dir = args[2]
    ca = "#{dir}/ca.pem"
    TCP.close_listener(listener)
    listener = TLS.listen("127.0.0.1", 0, TLS.server_context(TLS.ServerOptions(cert_file: "#{dir}/server.pem", key_file: "#{dir}/server-key.pem")).unwrap!).unwrap!
  end
  acceptor = Task.spawn(&accept_all, listener)
  d = Dial(port: TCP.local_port(listener), ca: ca, lines: lines)
  tasks = (1..clients).to_a.map do |_|
    Task.spawn(&client, d)
  end
  same = 0
  for t in tasks
    same = same + Task.await(t)
  end
  TCP.close_listener(listener)
  puts(same)
  puts(Task.await(acceptor))
end
"""


@RACE
@pytest.mark.parametrize("clients,lines,secure", [(32, 100, False), (8, 20, True)], ids=["tcp", "tls"])
def test_echo_clients_on_several_schedulers_get_every_line_back(tmp_path, repeats, clients, lines, secure):
    # A listener task hands each connection to a server task; every client task sends its lines one by one and
    # checks each echo. Reads, sends, accepts and connects are issued and resumed on any scheduler.
    bytecode = program(tmp_path, "echo", NET_ECHO)
    args = (str(clients), str(lines)) + ((TLS_DIR,) if secure else ())
    for _ in range(repeats):
        result = vm(bytecode, args=args)
        assert (result.code, result.stdout, result.stderr) == (0, "%d\n%d\n" % (clients * lines, clients * lines), "")


NET_DUPLEX = r"""struct Side
  socket: TCP.Socket
  lines: Int
end

struct Dial
  port: Int
  ca: String
  lines: Int
end

def read_all(side: Side) -> Int
  same = 0
  i = 0
  while i < side.lines
    if TCP.read_line(side.socket, 10000).unwrap! == "line #{i} " + "x" * (i % 300)
      same = same + 1
    end
    i = i + 1
  end
  return same
end

def duplex(side: Side) -> Int
  reader = Task.spawn(&read_all, side)
  i = 0
  while i < side.lines
    text = "line #{i} " + "x" * (i % 300) + "\n"
    if i % 3 == 0
      TCP.send(side.socket, text, 10000).unwrap!
    else
      TCP.write(side.socket, text, 10000).unwrap!
    end
    i = i + 1
  end
  TCP.flush(side.socket, 10000).unwrap!
  same = Task.await(reader)
  TCP.close(side.socket)
  return same
end

def dial(d: Dial) -> Int
  client = TLS.client_context(TLS.ClientOptions(ca_file: d.ca)).unwrap!
  socket = TLS.connect("localhost", d.port, client, 10000).unwrap!
  return duplex(Side(socket: socket, lines: d.lines))
end

def main() -> Void
  args = System.args()
  conns = args[0].to_i!
  lines = args[1].to_i!
  dir = args[2]
  server = TLS.server_context(TLS.ServerOptions(cert_file: "#{dir}/server.pem", key_file: "#{dir}/server-key.pem")).unwrap!
  listener = TLS.listen("127.0.0.1", 0, server).unwrap!
  d = Dial(port: TCP.local_port(listener), ca: "#{dir}/ca.pem", lines: lines)
  tasks: List[Task[Int]] = []
  k = 0
  while k < conns
    tasks = tasks.push(Task.spawn(&dial, d))
    tasks = tasks.push(Task.spawn(&duplex, Side(socket: TCP.accept(listener, 10000).unwrap!, lines: lines)))
    k = k + 1
  end
  same = 0
  for t in tasks
    same = same + Task.await(t)
  end
  TCP.close_listener(listener)
  puts(same)
end
"""


@RACE
def test_tls_writes_beside_reads_that_wait_keep_both_streams_whole(tmp_path, repeats):
    # Each end of each connection writes its lines while a reader task of the same socket waits for the peer's:
    # the sends and writes encrypt on a scheduler while the I/O thread decrypts on the same session.
    bytecode = program(tmp_path, "duplex", NET_DUPLEX)
    for _ in range(repeats):
        result = vm(bytecode, args=("8", "2000", TLS_DIR))
        assert (result.code, result.stdout, result.stderr) == (0, "%d\n" % (16 * 2000), "")


NET_CANCEL = r"""struct Wait
  kind: String
  port: Int
  ca: String
end

def big() -> String
  text = "abcdefgh"
  round = 0
  while round < 23
    text = text + text
    round = round + 1
  end
  return text
end

def wait(w: Wait) -> Result[String]
  if w.kind == "accept"
    listener = try TCP.listen("127.0.0.1", w.port)
    socket = try TCP.accept(listener, 60000)
    TCP.close(socket)
    return ok("accepted")
  end
  if w.kind == "handshake"
    socket = try TLS.connect("localhost", w.port, TLS.client_context(TLS.ClientOptions(ca_file: w.ca)).unwrap!, 60000)
    TCP.close(socket)
    return ok("handshaken")
  end
  socket = try TCP.connect("127.0.0.1", w.port, 60000)
  if w.kind == "send"
    try TCP.send(socket, big(), 60000)
    return ok("sent")
  end
  return TCP.read_line(socket, 60000)
end

def hold(w: Wait) -> Result[String]
  return wait(w)
end

def crash(w: Wait) -> Result[Int]
  Task.spawn(&hold, Wait(kind: "read", port: w.port, ca: w.ca))
  Task.spawn(&hold, Wait(kind: "send", port: w.port, ca: w.ca))
  Task.spawn(&hold, Wait(kind: "handshake", port: w.port, ca: w.ca))
  Task.sleep(50)
  zero = 0
  return ok(1 / zero)
end

def main() -> Void
  ca = "#{System.args()[0]}/ca.pem"
  silent = TCP.listen("127.0.0.1", 0).unwrap!
  port = TCP.local_port(silent)
  probe = TCP.listen("127.0.0.1", 0).unwrap!
  free = TCP.local_port(probe)
  TCP.close_listener(probe)
  waits = [
    Wait(kind: "read", port: port, ca: ca),
    Wait(kind: "send", port: port, ca: ca),
    Wait(kind: "handshake", port: port, ca: ca),
    Wait(kind: "accept", port: free, ca: ca),
    Wait(kind: "read", port: port, ca: ca),
    Wait(kind: "send", port: port, ca: ca),
    Wait(kind: "handshake", port: port, ca: ca),
  ]
  results = Task.map(waits, 8, 200, &wait)
  for r in results
    IO.inspect(r)
  end
  owner = Task.spawn(&crash, Wait(kind: "", port: port, ca: ca))
  case Task.await(owner)
    ok(n) -> puts(n)
    error(e) -> puts("owner: #{e}")
  end
  again = TCP.listen("127.0.0.1", free)
  puts(again.ok?)
  TCP.close_listener(again.unwrap!)
  TCP.close_listener(silent)
  tries = 0
  while Task.pending_count() > 0 && tries < 500
    Task.sleep(10)
    tries = tries + 1
  end
  puts(Task.pending_count())
end
"""


@RACE
def test_net_waits_cancelled_from_other_schedulers_end_and_free_their_port(tmp_path, repeats):
    # Task.map's limit cancels tasks parked in read_line, a 64 MiB send, a TLS handshake that the peer never answers
    # and an accept; then a crashing owner cancels its children parked the same way. The jobs are cancelled by
    # whichever scheduler runs the canceller, the run ends, no task is left (the crashed owner's children end on
    # their own schedulers, so main waits for the count to reach 0), and the accept's port is free again.
    # Windows takes a 64 MiB send into its buffers at once (as in test_vm_tcp.py), so there the send may end first,
    # and on Windows this case does not prove that a parked send is cancelled; the other systems do.
    bytecode = program(tmp_path, "net_cancel", NET_CANCEL)
    timed_out = 'error("task: timed out", kind: "task.timeout")'
    sends = {timed_out, 'ok("sent")'} if WINDOWS else {timed_out}
    for _ in range(repeats):
        result = vm(bytecode, args=(TLS_DIR,))
        lines = result.stdout.splitlines()
        assert (result.code, lines[0], lines[2:5], lines[6], lines[8:]) == (
            0, timed_out, [timed_out] * 3, timed_out, ["true", "0"]), result.stderr
        assert {lines[1], lines[5]} <= sends, result.stdout
        assert lines[7].startswith("owner: task crashed: RUNTIME-DIVISION-BY-ZERO"), lines[7]


NET_DEADLINE = r"""struct Late
  socket: TCP.Socket
  delay: Int
end

struct Dial
  port: Int
  ca: String
  deadline: Int
end

def write_late(l: Late) -> Result[Void]
  Task.sleep(l.delay)
  return TCP.send(l.socket, "late\n", 5000)
end

def race(socket: TCP.Socket) -> String
  got = TCP.read_line(socket, 20)
  case got
    ok(line) -> return line
    error(e) -> return "#{e} then #{TCP.read_line(socket, 1000)}"
  end
end

def dial(d: Dial) -> String
  case TLS.connect("localhost", d.port, TLS.client_context(TLS.ClientOptions(ca_file: d.ca)).unwrap!, d.deadline)
    ok(socket) ->
      TCP.close(socket)
      return "ok"
    error(e) -> return e.message
  end
end

def serve_tls(listener: TCP.Listener) -> Int
  count = 0
  socket = TCP.accept(listener, 2000)
  while socket.ok? || socket.message != "network: listener is closed"
    if socket.ok?
      TCP.close(socket.unwrap!)
    end
    count = count + 1
    socket = TCP.accept(listener, 2000)
  end
  return count
end

def main() -> Void
  listener = TCP.listen("127.0.0.1", 0).unwrap!
  port = TCP.local_port(listener)
  seen: Map[String, Int] = {}
  k = 0
  while k < 24
    near = TCP.connect("127.0.0.1", port, 5000).unwrap!
    far = TCP.accept(listener, 5000).unwrap!
    writer = Task.spawn(&write_late, Late(socket: far, delay: 14 + k % 12))
    reader = Task.spawn(&race, near)
    outcome = Task.await(reader)
    _ = Task.await(writer)
    seen = seen.put(outcome, seen.get(outcome, 0) + 1)
    TCP.close(near)
    TCP.close(far)
    k = k + 1
  end
  TCP.close_listener(listener)
  for key in seen.keys
    puts(key)
  end
  puts("--")
  dir = System.args()[0]
  secure = TLS.listen("127.0.0.1", 0, TLS.server_context(TLS.ServerOptions(cert_file: "#{dir}/server.pem", key_file: "#{dir}/server-key.pem")).unwrap!).unwrap!
  server = Task.spawn(&serve_tls, secure)
  dials: Map[String, Int] = {}
  k = 1
  while k <= 24
    got = Task.await(Task.spawn(&dial, Dial(port: TCP.local_port(secure), ca: "#{dir}/ca.pem", deadline: k)))
    dials = dials.put(got, dials.get(got, 0) + 1)
    k = k + 1
  end
  TCP.close_listener(secure)
  Task.await(server)
  for key in dials.keys
    puts(key)
  end
end
"""


@RACE
def test_net_deadlines_that_pass_during_a_step_give_the_result_or_the_timeout(tmp_path, repeats):
    # A read whose 20 ms deadline races a writer task that sends at 14 to 25 ms: the line, or the timeout and then a
    # closed socket, never both. TLS connects whose deadline (1 to 24 ms) falls in the handshake: ok or the timeout.
    bytecode = program(tmp_path, "net_deadline", NET_DEADLINE)
    reads = {"late", 'network: operation timed out then error("network: socket is closed", kind: "net.closed")'}
    dials = {"ok", "network: operation timed out"}
    for _ in range(repeats):
        result = vm(bytecode, args=(TLS_DIR,))
        assert (result.code, result.stderr) == (0, "")
        first, second = result.stdout.split("--\n")
        assert set(first.splitlines()) <= reads and set(second.splitlines()) <= dials, result.stdout


NET_CLOSE = r"""struct Dial
  port: Int
  ca: String
end

def big() -> String
  text = "abcdefgh"
  round = 0
  while round < 23
    text = text + text
    round = round + 1
  end
  return text
end

def read(socket: TCP.Socket) -> Result[String]
  return TCP.read_line(socket, 60000)
end

def write(socket: TCP.Socket) -> Result[Void]
  return TCP.send(socket, big(), 60000)
end

def closer(socket: TCP.Socket) -> Void
  Task.sleep(100)
  TCP.close(socket)
end

def open(d: Dial) -> Result[TCP.Socket]
  if d.ca == ""
    return TCP.connect("127.0.0.1", d.port, 5000)
  end
  return TLS.connect("localhost", d.port, TLS.client_context(TLS.ClientOptions(ca_file: d.ca)).unwrap!, 5000)
end

def own(listener: TCP.Listener) -> Result[Int]
  Task.sleep(10)
  zero = 0
  return ok(1 / zero)
end

def parked(listener: TCP.Listener, ca: String) -> Void
  dial = Task.spawn(&open, Dial(port: TCP.local_port(listener), ca: ca))
  far = TCP.accept(listener, 5000).unwrap!
  near = Task.await(dial).unwrap!
  reader = Task.spawn(&read, near)
  writer = Task.spawn(&write, near)
  Task.spawn(&closer, near)
  IO.inspect(Task.await(reader))
  IO.inspect(Task.await(writer))
  IO.inspect(TCP.read_line(near, 1000))
  TCP.close(far)
  TCP.close_listener(listener)
end

def main() -> Void
  dir = System.args()[0]
  parked(TCP.listen("127.0.0.1", 0).unwrap!, "")
  parked(TLS.listen("127.0.0.1", 0, TLS.server_context(TLS.ServerOptions(cert_file: "#{dir}/server.pem", key_file: "#{dir}/server-key.pem")).unwrap!).unwrap!, "#{dir}/ca.pem")
  listener = TCP.listen("127.0.0.1", 0).unwrap!
  port = TCP.local_port(listener)
  case Task.await(Task.spawn_owning(&own, listener))
    ok(n) -> puts(n)
    error(_) -> puts("owner crashed")
  end
  again = TCP.listen("127.0.0.1", port)
  puts(again.ok?)
  TCP.close_listener(again.unwrap!)
end
"""


@RACE
def test_a_close_from_another_scheduler_ends_parked_reads_and_sends(tmp_path, repeats):
    # On a TCP and on a TLS socket, one task waits in read_line and one in a 64 MiB send that the peer never reads;
    # a third task closes the socket. Both waits end with the closed error. Then a task that owns a listener crashes,
    # and the listener's port can be bound again.
    bytecode = program(tmp_path, "net_close", NET_CLOSE)
    expected = '\n'.join(['error("network: socket is closed", kind: "net.closed")'] * 6 + ["owner crashed", "true", ""])
    for _ in range(repeats):
        result = vm(bytecode, args=(TLS_DIR,))
        assert (result.code, result.stdout) == (0, expected), result.stderr


NET_ORDER = r"""struct Job
  socket: TCP.Socket
  id: Int
  count: Int
  buffered: Bool
end

# Sends `count` numbered lines; the padding varies so some sends fill the peer's small buffer and park. A buffered
# job writes four lines of five into the socket's write buffer, sends the fifth, and flushes at the end.
def writer(job: Job) -> Result[Int]
  i = 0
  while i < job.count
    pad = "x" * ((i * 7919 + job.id * 104729) % 9000)
    line = "#{job.id} #{i} #{pad}\n"
    if job.buffered and i % 5 != 4
      try TCP.write(job.socket, line, 60000)
    else
      try TCP.send(job.socket, line, 60000)
    end

    i = i + 1
  end

  if job.buffered
    try TCP.flush(job.socket, 60000)
  end

  return ok(job.count)
end

# Waits for the peer's "bye" (it has read every line). It starts while the writers write, so on a TLS socket the
# writes before its read go out from the schedulers and those after it through the I/O thread, which reads.
def await_bye(socket: TCP.Socket) -> Result[Void]
  Task.sleep(20)
  line = try TCP.read_line(socket, 60000)
  if line != "bye"
    return error("unexpected #{line}")
  end

  return ok()
end

def main() -> Void
  args = System.args()
  sockets = args[0].to_i.unwrap!
  tasks = args[1].to_i.unwrap!
  count = args[2].to_i.unwrap!
  buffered = args[3].end_with?("write")
  listener = TCP.listen("127.0.0.1", 0).unwrap!
  if args[3].start_with?("tls")
    context = TLS.server_context(TLS.ServerOptions(cert_file: "#{args[4]}/server.pem", key_file: "#{args[4]}/server-key.pem"))
    listener = TLS.listen("127.0.0.1", 0, context.unwrap!).unwrap!
  end

  puts(TCP.local_port(listener))
  IO.flush()
  accepted: List[TCP.Socket] = []
  jobs: List[Task[Result[Int]]] = []
  byes: List[Task[Result[Void]]] = []
  k = 0
  while k < sockets
    socket = TCP.accept(listener, 60000).unwrap!
    accepted = accepted.push(socket)
    # Half of the sockets get a small write buffer, so their writes wait for room.
    if buffered and k % 2 == 0
      TCP.write_limit(socket, 4096).unwrap!
    end

    id = 0
    while id < tasks
      jobs = jobs.push(Task.spawn(&writer, Job(socket: socket, id: id, count: count, buffered: buffered)))
      id = id + 1
    end

    byes = byes.push(Task.spawn(&await_bye, socket))
    k = k + 1
  end

  sent = 0
  for job in jobs
    sent = sent + Task.await(job).unwrap!
  end

  for bye in byes
    Task.await(bye).unwrap!
  end

  for socket in accepted
    TCP.close(socket)
  end

  puts("sent #{sent}")
end
"""


def padding(task, seq):
    return (seq * 7919 + task * 104729) % 9000


def read_ordered_lines(port, tasks, count, problems, secure=False):
    """A slow reader with a small receive window: it checks that each task's lines come whole, once and in order. A
    failure of the peer itself (a timeout) is a problem too, so the test names it."""
    try:
        read_lines_in_order(port, tasks, count, problems, secure)
    except Exception as failure:
        problems.append(repr(failure))


def read_lines_in_order(port, tasks, count, problems, secure):
    with socket.socket() as raw:
        raw.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4096)
        raw.settimeout(60)
        raw.connect(("127.0.0.1", port))
        peer = raw
        if secure:
            peer = ssl.create_default_context(cafile=TLS_DIR + "/ca.pem").wrap_socket(raw, server_hostname="localhost")
        expected, pending, lines, reads = [0] * tasks, b"", 0, 0
        while lines < tasks * count:
            chunk = peer.recv(2048)
            if not chunk:
                problems.append("end of input after %d lines" % lines)
                return
            reads += 1
            if reads % 16 == 0:
                time.sleep(0.001)
            pending += chunk
            while b"\n" in pending:
                line, _, pending = pending.partition(b"\n")
                task, seq, pad = line.split(b" ")
                task, seq = int(task), int(seq)
                if seq != expected[task] or len(pad) != padding(task, seq) or pad.strip(b"x"):
                    problems.append("task %d: line %d where %d was due" % (task, seq, expected[task]))
                expected[task] = seq + 1
                lines += 1
        if pending:
            problems.append("bytes after the last line")
        peer.sendall(b"bye\n")
        if peer.recv(1) != b"":
            problems.append("no end of input after bye")


@RACE
@pytest.mark.parametrize("mode", ["send", "write", "tls-send", "tls-write"])
def test_sends_of_many_tasks_on_many_sockets_keep_their_order_beside_a_slow_reader(tmp_path, repeats, mode):
    # 16 sockets, 4 tasks on each sending 60 numbered lines of up to 9000 bytes, on four schedulers. Most sends go out
    # from the scheduler (the direct send, #1188); a peer with a 4 KiB receive window that pauses between reads makes
    # some of them fill the kernel's buffer and hand the rest to the I/O thread. Each peer reads every line of each
    # task once, whole and in order. A smoke test: it rarely hits the window where a second send could overtake the
    # rest of a first (it passes without the writer lock's hold); the proof of that order is
    # test_a_send_waits_for_a_direct_send_of_another_task in vm/tests/net_test.c. In the `write` mode the tasks use the
    # write buffer (TCP.write, a send every fifth line, a flush at the end), half of the sockets with a 4 KiB limit. The
    # tls modes do the same over TLS (#1713), where a read that starts meanwhile takes the session to the I/O thread.
    bytecode = program(tmp_path, "net_order", NET_ORDER)
    sockets, tasks, count = 16, 4, 60
    secure = mode.startswith("tls")
    for _ in range(repeats):
        problems, code, out, err = run_with_peers([bytecode, str(sockets), str(tasks), str(count), mode, TLS_DIR],
                                                  sockets,
                                                  lambda port, seen: read_ordered_lines(port, tasks, count, seen, secure))
        assert (problems, code, out) == ([], 0, "sent %d\n" % (sockets * tasks * count)), err


def run_with_peers(args, sockets, peer):
    """Runs the program, which prints its port first, beside one thread per socket that runs peer(port, problems)."""
    process = subprocess.Popen([*vm_command(), *FLAGS, "--", *args], stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                               stderr=subprocess.PIPE, env=vm_environment(), text=True)
    try:
        port = int(process.stdout.readline())
        problems = []
        peers = [threading.Thread(target=peer, args=(port, problems)) for _ in range(sockets)]
        for thread in peers:
            thread.start()
        for thread in peers:
            thread.join()
        out, err = process.communicate(timeout=60)
        return problems, process.returncode, out, err
    finally:
        if process.poll() is None:
            process.kill()
            process.wait()


NET_TAKE = r"""struct Reader
  socket: TCP.Socket
  id: Int
end

# Reads numbered lines until the input ends or the socket is closed; the numbers one reader gets must rise.
def reader(r: Reader) -> Result[Int]
  count = 0
  last = -1
  line = TCP.read_line(r.socket, 60000)
  while Result.ok?(line)
    seq = line.unwrap!.to_i.unwrap!
    if seq <= last
      return error("reader #{r.id}: #{seq} after #{last}")
    end

    last = seq
    count = count + 1
    line = TCP.read_line(r.socket, 60000)
  end

  return ok(count)
end

def closer(socket: TCP.Socket) -> Result[Int]
  Task.sleep(5)
  TCP.close(socket)
  return ok(0)
end

def main() -> Void
  args = System.args()
  sockets = args[0].to_i.unwrap!
  readers = args[1].to_i.unwrap!
  listener = TCP.listen("127.0.0.1", 0).unwrap!
  puts(TCP.local_port(listener))
  IO.flush()
  jobs: List[Task[Result[Int]]] = []
  cut: List[Task[Result[Int]]] = []
  k = 0
  while k < sockets
    socket = TCP.accept(listener, 60000).unwrap!
    # A read that waits and is cancelled before any byte comes leaves the input to the readers below.
    _ = Task.map([socket], 1, 5) do |s| TCP.read_line(s, 60000) end
    TCP.send(socket, "go\n", 60000).unwrap!
    id = 0
    while id < readers
      task = Task.spawn(&reader, Reader(socket: socket, id: id))
      if k == 0
        cut = cut.push(task)
      else
        jobs = jobs.push(task)
      end

      id = id + 1
    end

    if k == 0
      cut = cut.push(Task.spawn(&closer, socket))
    end

    k = k + 1
  end

  got = 0
  for job in jobs
    got = got + Task.await(job).unwrap!
  end

  for job in cut
    _ = Task.await(job).unwrap!
  end

  puts("read #{got}")
end
"""


def send_numbered_lines(port, count, problems):
    """Waits for "go", then sends `count` numbered lines in bursts of 1 to 2000 lines, now and then after a pause, so
    reads find whole lines, cut lines and nothing buffered."""
    try:
        with socket.socket() as peer:
            peer.settimeout(60)
            peer.connect(("127.0.0.1", port))
            if peer.recv(3) != b"go\n":
                problems.append("no go")
                return
            seq, burst = 0, 1
            while seq < count:
                n = min(burst, count - seq)
                peer.sendall(b"".join(b"%d\n" % k for k in range(seq, seq + n)))
                seq += n
                burst = burst * 7 % 2003
                if burst % 3 == 0:
                    time.sleep(0.001)
            peer.shutdown(socket.SHUT_WR)
            while peer.recv(65536):
                pass
    except OSError:
        pass  # the socket that the program closes
    except Exception as failure:
        problems.append(repr(failure))


@RACE
def test_reads_of_many_tasks_take_every_line_once_from_buffered_input(tmp_path, repeats):
    # 8 sockets, 4 reader tasks on each, on four schedulers. A read that the buffered input answers takes it on its
    # scheduler, and one that finds too little waits on the I/O thread (#1197); a cancelled read leaves the input
    # first. Every line reaches one reader once, and each reader's lines rise. The program closes the first socket
    # while its readers take from it, which the readers end on (its lines are not counted).
    bytecode = program(tmp_path, "net_take", NET_TAKE)
    sockets, readers, count = 8, 4, 20000
    for _ in range(repeats):
        problems, code, out, err = run_with_peers([bytecode, str(sockets), str(readers)], sockets,
                                                  lambda port, seen: send_numbered_lines(port, count, seen))
        assert (problems, code, out) == ([], 0, "read %d\n" % ((sockets - 1) * count)), err


OWNER_CRASH = r"""def crash() -> Result[Int]
  zero = 0
  return ok(1 / zero)
end

def own_listener(listener: TCP.Listener) -> Result[Int]
  return crash()
end

def own_socket(socket: TCP.Socket) -> Result[Int]
  return crash()
end

def own_process(p: Process) -> Result[Int]
  return crash()
end

def accepted(got: Result[TCP.Socket]) -> String
  case got
    ok(socket) ->
      TCP.close(socket)
      return "accepted"
    error(e) -> return e.message
  end
end

def tally(seen: Map[String, Int], label: String, got: String) -> Map[String, Int]
  key = "#{label}: #{got}"
  return seen.put(key, seen.get(key, 0) + 1)
end

def main() -> Void
  python = System.args()[0]
  seen: Map[String, Int] = {}
  round = 0
  while round < 40
    listener = TCP.listen("127.0.0.1", 0).unwrap!
    port = TCP.local_port(listener)
    waiting = TCP.connect("127.0.0.1", port, 5000).unwrap!
    _ = Task.await(Task.spawn_owning(&own_listener, listener))
    seen = tally(seen, "accept", accepted(TCP.accept(listener, 1)))
    TCP.close(waiting)

    server = TCP.listen("127.0.0.1", 0).unwrap!
    near = TCP.connect("127.0.0.1", TCP.local_port(server), 5000).unwrap!
    far = TCP.accept(server, 5000).unwrap!
    _ = Task.await(Task.spawn_owning(&own_socket, far))
    seen = tally(seen, "send", "#{TCP.send(far, "x\n", 1000)}")
    seen = tally(seen, "peer", "#{TCP.read_line(near, 5000)}")
    TCP.close(near)
    TCP.close_listener(server)

    child = Process.spawn(python, ["-c", "import time; time.sleep(60)"], Process.Options(timeout_ms: 5000)).unwrap!
    _ = Task.await(Task.spawn_owning(&own_process, child))
    seen = tally(seen, "wait", "#{Process.wait(child, 1000)}")
    round = round + 1
  end
  for key in seen.keys.sort
    puts("#{key} x#{seen.get(key, 0)}")
  end
end
"""

OWNER_CRASH_PORT = r"""def own(listener: TCP.Listener) -> Result[Int]
  zero = 0
  return ok(1 / zero)
end

def main() -> Void
  listener = TCP.listen("127.0.0.1", 0).unwrap!
  port = TCP.local_port(listener)
  _ = Task.await(Task.spawn_owning(&own, listener))
  puts("#{port}")
  _ = IO.gets()
end
"""


@RACE
def test_handles_of_a_crashed_owner_are_closed_when_its_await_returns(tmp_path, repeats):
    # #402: a listener, a socket and a child that a task owns itself are closed by the time the caller's Task.await of
    # that crashed task returns: the I/O thread runs the close step, posted at the owner's end, before any step that
    # the woken caller posts. It does not pin the order inside finish_task (the close and the wake both run under
    # rt->sync, and the FIFO inbox orders the close first either way); the descendant cases below cover the gap that
    # order did leave. Each run checks 40 rounds of each kind.
    bytecode = program(tmp_path, "owner_crash", OWNER_CRASH)
    expected = ['accept: network: listener is closed x40', 'peer: error("network: end of input", kind: "net.eof") x40',
                'send: error("network: socket is closed", kind: "net.closed") x40', 'wait: error("process: process is closed", kind: "process.closed") x40']
    for _ in range(repeats):
        result = vm(bytecode, args=(PYTHON,), timeout=120)
        assert (result.code, result.stdout.splitlines()) == (0, expected), result.stderr


@RACE
def test_the_port_of_a_crashed_owner_refuses_a_peer_once_its_await_returns(tmp_path, repeats):
    # #402, seen from outside the run: the peer connects as soon as the run prints the port, which the run does after
    # the await of the listener's crashed owner. The listener is closed by then, so the connection is refused.
    bytecode = program(tmp_path, "owner_crash_port", OWNER_CRASH_PORT)
    for _ in range(5 * repeats):
        process = subprocess.Popen([*vm_command(), *FLAGS, "--", bytecode], stdin=subprocess.PIPE,
                                   stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, env=vm_environment())
        try:
            assert wait_readable(process.stdout.fileno(), 30), "the run printed no port"
            port = int(process.stdout.readline())
            with pytest.raises(ConnectionRefusedError):
                socket.create_connection(("127.0.0.1", port), timeout=5).close()
            process.stdin.close()
            assert process.wait(timeout=30) == 0
        finally:
            kill_process(process.pid)
            process.stdout.close()


OWNER_DESCENDANTS = r"""struct Ending
  kind: String
  up: Channel[Channel[Int]]
  down: Channel[Channel[Int]]
end

def spin(listener: TCP.Listener) -> Result[Int]
  k = 0
  while k < 50000000
    k = k + 1
  end
  return ok(k)
end

def wait(listener: TCP.Listener) -> Result[Int]
  case TCP.accept(listener, 60000)
    ok(socket) -> TCP.close(socket)
    error(_) -> return ok(0)
  end
  return ok(1)
end

def crash() -> Result[Int]
  zero = 0
  return ok(1 / zero)
end

def crash_busy(listener: TCP.Listener) -> Result[Int]
  Task.spawn_owning(&spin, listener)
  return crash()
end

def crash_wait(listener: TCP.Listener) -> Result[Int]
  Task.spawn_owning(&wait, listener)
  return crash()
end

def cancel_busy(listener: TCP.Listener) -> Result[Int]
  Task.spawn_owning(&spin, listener)
  Task.sleep(60000)
  return ok(0)
end

def middle(listener: TCP.Listener) -> Result[Int]
  Task.spawn_owning(&spin, listener)
  return spin(listener)
end

def crash_nested(listener: TCP.Listener) -> Result[Int]
  Task.spawn_owning(&middle, listener)
  Task.sleep(2)
  return crash()
end

def cancel_nested(listener: TCP.Listener) -> Result[Int]
  Task.spawn_owning(&middle, listener)
  Task.sleep(60000)
  return ok(0)
end

def spin_channel(inner: Channel[Int]) -> Result[Int]
  k = 0
  while k < 50000000
    k = k + 1
  end
  return ok(k)
end

def hand_on(up: Channel[Channel[Int]]) -> Result[Int]
  inner: Channel[Int] = Channel.new(1)
  Task.spawn_owning(&spin_channel, inner)
  try up.send(inner, 5000)
  Task.sleep(60000)
  return ok(0)
end

def ended_middle(e: Ending) -> Result[Channel[Int]]
  if e.kind.start_with?("map")
    _results = Task.map([e.up], 1, 200, &hand_on)
    return e.up.recv(5000)
  end
  middle = Task.spawn(&hand_on, e.up)
  inner = try e.up.recv(5000)
  Task.cancel(middle)
  return ok(inner)
end

def ending(e: Ending) -> Result[Int]
  inner = try ended_middle(e)
  try e.down.send(inner, 5000)
  if e.kind.end_with?("crash")
    return crash()
  end
  Task.sleep(60000)
  return ok(0)
end

def sent(got: Result[Void]) -> String
  case got
    ok(_) -> return "sent"
    error(e) -> return e.message
  end
end

def start(kind: String, listener: TCP.Listener) -> Task[Result[Int]]
  case kind
    "crash-busy" -> return Task.spawn_owning(&crash_busy, listener)
    "crash-wait" -> return Task.spawn_owning(&crash_wait, listener)
    "crash-nested" -> return Task.spawn_owning(&crash_nested, listener)
    "cancel-nested" -> return Task.spawn_owning(&cancel_nested, listener)
    _ -> return Task.spawn_owning(&cancel_busy, listener)
  end
end

def accepted(got: Result[TCP.Socket]) -> String
  case got
    ok(socket) ->
      TCP.close(socket)
      return "accepted"
    error(e) -> return e.message
  end
end

def main() -> Void
  seen: Map[String, Int] = {}
  for kind in ["crash-busy", "crash-wait", "crash-nested", "cancel-busy", "cancel-nested"]
    round = 0
    while round < 100
      listener = TCP.listen("127.0.0.1", 0).unwrap!
      waiting = TCP.connect("127.0.0.1", TCP.local_port(listener), 5000).unwrap!
      owner = start(kind, listener)
      if kind.start_with?("cancel")
        Task.sleep(2)
        Task.cancel(owner)
      end
      _ = Task.await(owner)
      key = "#{kind}: #{accepted(TCP.accept(listener, 1))}"
      seen = seen.put(key, seen.get(key, 0) + 1)
      TCP.close(waiting)
      round = round + 1
    end
  end
  for kind in ["map-cancel", "map-crash", "middle-cancel", "middle-crash"]
    rounds = 100
    if kind.start_with?("map")
      rounds = 20
    end
    round = 0
    while round < rounds
      up: Channel[Channel[Int]] = Channel.new(1)
      down: Channel[Channel[Int]] = Channel.new(1)
      owner = Task.spawn(&ending, Ending(kind: kind, up: up, down: down))
      inner = down.recv(5000).unwrap!
      if kind.end_with?("cancel")
        Task.cancel(owner)
      end
      _ = Task.await(owner)
      key = "#{kind}: #{sent(inner.send(1, 1))}"
      seen = seen.put(key, seen.get(key, 0) + 1)
      round = round + 1
    end
  end
  for key in seen.keys.sort
    puts("#{key} x#{seen.get(key, 0)}")
  end
end
"""


@HEAVY_RACE
def test_handles_held_by_cancelled_descendants_are_closed_when_the_await_of_their_ancestor_returns(tmp_path, repeats):
    # #402, the nested case: the owner hands the listener on to a child (and, nested, the child to a grandchild), then
    # crashes or is cancelled. The cancel of a descendant that runs on another scheduler (busy, or just starting its
    # accept) is deferred to the end of its turn, so the owner's end waits for it (hold in vm/task.c): Task.await of
    # the owner returns only once the listener is closed, and the pending connection is never accepted. Without the
    # hold, about a quarter of the rounds accept it. The map-* and middle-* kinds cover a descendant that an earlier
    # cancel holds already: the owner cancels the middle task (or Task.map times out the item) whose child owns a
    # channel and keeps running, the child moves up to the owner, then the owner crashes or is cancelled. The owner's
    # end must wait for the child through the top of its holder chain; a send to the child's channel right after the
    # await must fail. Before that fix about half of those rounds sent. 100 rounds of each kind per run, 20 of the map-*
    # kinds: the item's 200 ms deadline counts from its spawn and must leave it time to send its channel up, which 20 ms
    # did not on a loaded runner (#528), and every map round waits out the whole deadline.
    bytecode = program(tmp_path, "owner_descendants", OWNER_DESCENDANTS)
    kinds = ["cancel-busy", "cancel-nested", "crash-busy", "crash-nested", "crash-wait"]
    expected = [f"{kind}: network: listener is closed x100" for kind in kinds]
    expected += [f"{kind}: channel: closed x20" for kind in ["map-cancel", "map-crash"]]
    expected += [f"{kind}: channel: closed x100" for kind in ["middle-cancel", "middle-crash"]]
    for _ in range(repeats):
        result = vm(bytecode, timeout=120)
        assert (result.code, result.stdout.splitlines()) == (0, expected), result.stderr


DEEP_CANCEL = r"""struct Level
  depth: Int
  ready: Channel[Int]
end

def spin(ready: Channel[Int]) -> Result[Int]
  try ready.send(1, 60000)
  k = 0
  while k < 2000000000
    k = k + 1
  end
  return ok(k)
end

def level(l: Level) -> Result[Int]
  if l.depth == 0
    return spin(l.ready)
  end
  Task.spawn(&level, Level(depth: l.depth - 1, ready: l.ready))
  Task.sleep(600000)
  return ok(0)
end

def main() -> Void
  ready: Channel[Int] = Channel.new(1)
  root = Task.spawn(&level, Level(depth: System.args()[0].to_i.unwrap!, ready: ready))
  ready.recv(60000).unwrap!
  # The leaf must be running, not waiting in a run queue: a queued task ends at once and the walk never holds it.
  Task.sleep(50)
  t0 = Time.monotonic_ms()
  Task.cancel(root)
  puts("cancel #{Time.monotonic_ms() - t0}")
  IO.inspect(Task.await(root))
end
"""


def test_one_cancel_of_a_deep_line_with_a_busy_leaf_costs_linear_time(tmp_path):
    # #499: the leaf runs on another scheduler, so the cancel walk holds it, and each ancestor it ends moves the leaf
    # up into the next one. Holding the leaf again at every level climbed its whole holder chain: one Task.cancel at
    # depth 32000 took about 26 s under rt->sync. The walk is linear now (a few ms); the bound leaves room for slow runs.
    bytecode = program(tmp_path, "deep_cancel", DEEP_CANCEL)
    result = vm(bytecode, args=["32000"], timeout=scaled(120))
    lines = result.stdout.splitlines()
    assert (result.code, lines[1:]) == (0, ["error(\"task: cancelled\", kind: \"task.cancelled\")"]), result.stderr
    assert int(lines[0].removeprefix("cancel ")) < scaled(1500), lines[0]


NET_STOP = r"""def read(socket: TCP.Socket) -> Result[String]
  return TCP.read_line(socket, 60000)
end

def accept(listener: TCP.Listener) -> Result[TCP.Socket]
  return TCP.accept(listener, 60000)
end

def main() -> Void
  dir = System.args()[0]
  plain = TCP.listen("127.0.0.1", 0).unwrap!
  secure = TLS.listen("127.0.0.1", 0, TLS.server_context(TLS.ServerOptions(cert_file: "#{dir}/server.pem", key_file: "#{dir}/server-key.pem")).unwrap!).unwrap!
  puts("#{TCP.local_port(plain)} #{TCP.local_port(secure)}")
  one = TCP.accept(plain, 10000).unwrap!
  two = TCP.accept(secure, 10000).unwrap!
  Task.spawn(&accept, plain)
  Task.spawn(&read, two)
  waiting = Task.spawn(&read, one)
  Task.sleep(50)
  puts("ready")
  if System.args()[1] == "exit"
    Task.sleep(50)
    System.exit(3)
  end
  IO.inspect(Task.await(waiting))
end
"""


@pytest.mark.parametrize("mode", [STOP_MODE, "exit"])
def test_a_stop_signal_or_an_exit_closes_open_sockets_and_tls_sessions(tmp_path, mode):
    # A run with a parked accept, a parked TCP read and a parked TLS read gets SIGTERM (Ctrl+Break on Windows), or main
    # calls System.exit(3)
    # on its scheduler: the run ends with the signal or 3, and the peer sees EOF on the TCP socket and close_notify on
    # the TLS one (a missing close_notify raises SSLEOFError).
    bytecode = program(tmp_path, "net_stop", NET_STOP)
    process = subprocess.Popen([*vm_command(), *FLAGS, "--", bytecode, TLS_DIR, mode], stdin=subprocess.DEVNULL,
                               stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=vm_environment(),
                               text=True, **NEW_GROUP)
    try:
        plain_port, secure_port = map(int, process.stdout.readline().split())
        context = ssl.create_default_context(cafile=TLS_DIR + "/ca.pem")
        with socket.create_connection(("127.0.0.1", plain_port), timeout=30) as plain, \
                context.wrap_socket(socket.create_connection(("127.0.0.1", secure_port), timeout=30),
                                    server_hostname="localhost", suppress_ragged_eofs=False) as secure:
            assert process.stdout.readline() == "ready\n"
            if mode == "signal":
                process.send_signal(STOP_SIGNAL)
            out, err = process.communicate(timeout=30)
            code = STOP_STATUS if mode == "signal" else 3
            assert (process.returncode, out, plain.recv(10), secure.recv(10)) == (code, "", b"", b""), err
    finally:
        if process.poll() is None:
            process.kill()
            process.wait()


NET_CLOSE_AT_END = r"""def churn(path: String) -> Int
  count = 0
  while true
    file = File.open(path, "read", 5000).unwrap!
    _ = File.close(file, 5000)
    count = count + 1
  end
  return count
end

def main() -> Void
  dir = System.args()[0]
  socket = TLS.connect("localhost", System.args()[1].to_i!, TLS.client_context(TLS.ClientOptions(ca_file: "#{dir}/ca.pem")).unwrap!, 5000).unwrap!
  Task.spawn(&churn, "#{dir}/ca.pem")
  Task.spawn(&churn, "#{dir}/ca.pem")
  TCP.send(socket, "hello\n", 5000).unwrap!
  TCP.read_line(socket, 5000).unwrap!
  _ = TCP.read_line(socket, 5000)
  TCP.close(socket)
end
"""


def serve_one_tls_12_session(listener, outcome):
    """Reads a line, answers it, sends close_notify and records whether the client answers with its own."""
    context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    # TLS 1.2 like tests/fixtures/tls-peer.py, the peer of the test_vm_tls.py case where close_notify went missing.
    context.maximum_version = ssl.TLSVersion.TLSv1_2
    context.load_cert_chain(TLS_DIR + "/server.pem", TLS_DIR + "/server-key.pem")
    conn, _ = listener.accept()
    conn.settimeout(30)
    with context.wrap_socket(conn, server_side=True) as tls:
        data = b""
        while not data.endswith(b"\n") and (chunk := tls.recv(4096)):
            data += chunk
        tls.sendall(b"bye\n")
        try:
            tls.unwrap()
            outcome.append("close_notify")
        except ssl.SSLEOFError:
            outcome.append("eof")


@RACE
def test_a_tls_close_right_before_main_returns_still_sends_close_notify(tmp_path, repeats):
    # TCP.close posts the close to the I/O thread and main returns at once. The I/O thread stops serving at the end
    # of the run, so a close posted after its last pass was left in the inbox and the socket ended without close_notify
    # (macOS CI, test_vm_tls.py on four schedulers). The two tasks that open and close a file keep the I/O thread busy,
    # which makes that late post likely.
    bytecode = program(tmp_path, "net_close_at_end", NET_CLOSE_AT_END)
    for _ in range(5 * repeats):
        outcome = []
        with socket.create_server(("127.0.0.1", 0)) as listener:
            server = threading.Thread(target=serve_one_tls_12_session, args=(listener, outcome))
            server.start()
            result = vm(bytecode, args=(TLS_DIR, str(listener.getsockname()[1])), timeout=60)
            server.join(60)
        assert (result.code, outcome) == (0, ["close_notify"]), result.stderr


NET_STALL = r"""def accept(listener: TCP.Listener) -> Result[TCP.Socket]
  return TCP.accept(listener, 60000)
end

def main() -> Void
  port = System.args()[0].to_i!
  listener = TCP.listen("127.0.0.1", 0).unwrap!
  Task.spawn(&accept, listener)
  short = TCP.connect("127.0.0.1", port, 5000).unwrap!
  long = TCP.connect("127.0.0.1", port, 5000).unwrap!
  IO.inspect(TCP.read_line(short, 300))
  IO.inspect(TCP.read_line(long, 60000))
end
"""


def test_waits_on_live_connections_are_no_stall_on_several_schedulers(tmp_path):
    # Every task waits on a socket whose peer holds it open, or on a live listener: the run waits, a read with a
    # deadline times out, and the other read ends when the peer closes.
    bytecode = program(tmp_path, "net_stall", NET_STALL)
    with socket.create_server(("127.0.0.1", 0)) as server:
        server.settimeout(30)
        process = subprocess.Popen([*vm_command(), *FLAGS, "--", bytecode, str(server.getsockname()[1])],
                                   stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                   env=vm_environment(), text=True)
        try:
            peers = [server.accept()[0], server.accept()[0]]
            try:
                process.wait(timeout=0.6)
            except subprocess.TimeoutExpired:
                pass
            assert process.poll() is None
            for peer in peers:
                peer.close()
            out, err = process.communicate(timeout=30)
        finally:
            if process.poll() is None:
                process.kill()
                process.wait()
    assert (process.returncode, out, err) == (
        0, 'error("network: operation timed out", kind: "net.timeout")\nerror("network: end of input", kind: "net.eof")\n', "")


def test_the_profile_and_blocking_output_take_one_scheduler_and_refuse_a_chosen_count(tmp_path):
    """The default count gives way to one scheduler next to the profile trace or the blocking output; a count above 1
    asked for by the flag or the variable is refused."""
    bytecode = program(tmp_path, "plain", "def main() -> Void\n  puts(1)\nend\n")
    for extra in ({"AGENTICA_VM_TRACE": "profile", "AGENTICA_VM_TRACE_FILE": str(tmp_path / "profile")},
                  {"AGENTICA_VM_TEST_BLOCKING_OUTPUT": "1"}):
        assert vm(bytecode, env=extra).code == 2
        chosen = run([*vm_command(), "--", bytecode], env=vm_environment({**extra, "AGENTICA_SCHEDULERS": "2"}))
        assert chosen.code == 2 and "needs one scheduler" in chosen.stderr
        default = run([*vm_command(), "--", bytecode], env=vm_environment(extra))
        assert (default.code, default.stdout) == (0, "1\n")
    plain = vm(bytecode)
    assert (plain.code, plain.stdout) == (0, "1\n")


@pytest.mark.parametrize("path", [path for path in diff.fixture_programs() if path.stem in ORDER], ids=lambda p: p.stem)
def test_a_fixture_whose_order_depends_on_tasks_keeps_its_golden_with_the_flag_at_one(path, tmp_path):
    """`--schedulers 1` alone, with AGENTICA_SCHEDULERS unset, gives the order of the golden."""
    unset = {"AGENTICA_SCHEDULERS": None}
    assert golden_outcome(path, tmp_path, ["--schedulers", "1"], env=unset) == diff.read_expected(path)


SPIN_AND_WAIT = """\
def spinner(n: Int) -> Int
  i = 0
  while true
    i = i + 1
  end
  return i
end

def reader(path: String) -> Result[String]
  if path == ""
    Task.sleep(60000)
    return ok("slept")
  end
  input = try File.open(path, "read", 60000)
  return File.read_line(input, 60000)
end

def main() -> Void
  Task.spawn(&spinner, 1)
  Task.spawn(&spinner, 2)
  path = ""
  if System.args().size > 0
    path = System.args()[0]
  end
  waiting = Task.spawn(&reader, path)
  puts("ready")
  IO.inspect(Task.await(waiting))
end
"""


def stop_a_run_with_spinners(tmp_path, *args):
    """The status and the output of a run with two spinning tasks and a waiting one, after the stop signal."""
    bytecode = program(tmp_path, "spin_wait", SPIN_AND_WAIT)
    process = subprocess.Popen([*vm_command(), *FLAGS, "--", bytecode, *args], stdin=subprocess.DEVNULL,
                               stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=vm_environment(),
                               text=True, **NEW_GROUP)
    try:
        assert process.stdout.readline() == "ready\n"
        process.send_signal(STOP_SIGNAL)
        out, _ = process.communicate(timeout=30)
    finally:
        if process.poll() is None:
            process.kill()
            process.wait()
    return process.returncode, out


@skip_if(UNDER_WINE, SKIP_HARNESS, "Wine has no console to break")
def test_a_stop_signal_ends_a_run_with_spinners_and_a_sleeper(tmp_path):
    # The I/O thread handles the signal (the schedulers keep it blocked) and ends the run at once, with spinning tasks
    # and a task asleep. The VM dies by the signal after its exit path (128 + 15 seen by a shell; 128 + 21 on Windows).
    assert stop_a_run_with_spinners(tmp_path) == (STOP_STATUS, "")


@host_only(WINDOWS or not hasattr(os, "mkfifo"),
           "a task blocked on a FIFO; " + FIFO_FILE_REASON + "; test_a_stop_signal_ends_a_run_with_spinners_and_a_sleeper "
           "above runs with Ctrl+Break, and test_ctrl_break_ends_a_run_whose_task_waits_for_standard_input in "
           "test_windows_console_stop.py ends a run whose task waits for a read")
def test_a_stop_signal_ends_a_run_with_spinners_and_a_blocked_reader(tmp_path):
    # The same, with a task blocked on a FIFO that is held open and never written.
    fifo = tmp_path / "held"
    os.mkfifo(fifo)
    held = os.open(fifo, os.O_RDWR)
    try:
        assert stop_a_run_with_spinners(tmp_path, str(fifo)) == (STOP_STATUS, "")
    finally:
        os.close(held)


def test_a_pending_read_of_standard_input_is_no_stall_on_several_schedulers(tmp_path):
    # A read of stdin with a writer that stays: the stdin poller is a live handle, so the run waits. Closing stdin
    # then ends the read with its normal result.
    bytecode = program(tmp_path, "gets", "def main() -> Void\n  IO.inspect(IO.gets())\nend\n")
    process = subprocess.Popen([*vm_command(), *FLAGS, "--", bytecode], stdin=subprocess.PIPE,
                               stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=vm_environment(),
                               text=True)
    try:
        try:
            process.wait(timeout=1)
        except subprocess.TimeoutExpired:
            pass
        assert process.poll() is None
        out, err = process.communicate(input="", timeout=30)
    finally:
        if process.poll() is None:
            process.kill()
            process.wait()
    one = run([*vm_command(), "--", bytecode], stdin="", env=vm_environment())
    assert (process.returncode, out, err) == (one.code, one.stdout, one.stderr)
    assert one.code == 0 and one.stdout.startswith("error(")


def test_the_front_end_runs_a_source_file_on_several_schedulers(tmp_path):
    source = tmp_path / "fan.agc"
    source.write_text(FAN_OUT, encoding="utf-8")
    result = run([vm_command()[0], *FLAGS, str(source)], env=vm_environment())
    assert (result.code, result.stdout, result.stderr) == (0, "%d\n" % expected_fan_out(), "")


# HTTP runs on several schedulers too: the server's state belongs to the I/O thread (vm/http_server.c), and the
# client in std/http is TCP and TLS sockets, channels and tasks.
HTTP_LOAD = r"""import HTTP from "std/http"

struct Load
  options: HTTP.ClientOptions
  base: String
  requests: Int
end

def handle(request: HTTP.Request) -> Result[HTTP.Response]
  if request.path == "/slow"
    Task.sleep(300)
  end
  return ok(HTTP.Response(status: 200, headers: [], body: request.path.bytes))
end

def load(l: Load) -> Int
  same = 0
  i = 0
  while i < l.requests
    r = HTTP.get_response("#{l.base}/#{i}", l.options)
    if r.ok? && r.unwrap!.body == "/#{i}".bytes
      same = same + 1
    end
    i = i + 1
  end
  return same
end

def slow(l: Load) -> Result[String]
  response = try HTTP.get_response(l.base + "/slow", l.options)
  return HTTP.text(response.body, response.headers)
end

# GETs until one fails: the count of answers before the server closed. A wrong body counts as a failure (-1000).
def until_closed(l: Load) -> Int
  answers = 0
  while true
    case HTTP.get_response("#{l.base}/#{answers}", l.options)
      ok(response) ->
        if response.body != "/#{answers}".bytes
          return -1000
        end
        answers = answers + 1
      error(_) -> return answers
    end
  end
  return answers
end

# CLIENTS tasks send REQUESTS requests each, beside callers that Task.map cancels at their 50 ms deadline while their
# requests wait on the server; every request of the load tasks gets its own path back.
def phase(base: String, clients: Int, requests: Int) -> Int
  options = HTTP.ClientOptions(timeout_ms: 20000)
  l = Load(options: options, base: base, requests: requests)
  tasks = (1..clients).to_a.map do |_|
    Task.spawn(&load, l)
  end
  cancelled = Task.map([l, l, l, l], 4, 50, &slow)
  same = 0
  for t in tasks
    same = same + Task.await(t)
  end
  for c in cancelled
    if c.ok?
      same = same - 1000
    end
  end
  return same
end

def main() -> Void
  args = System.args()
  certs = args[0]
  clients = args[1].to_i!
  requests = args[2].to_i!
  options = HTTP.ServerOptions(request_timeout_ms: 10000, idle_timeout_ms: 10000, max_connections: 8, max_body_bytes: 1024)
  plain = HTTP.serve("127.0.0.1", 0, HTTP.app(&handle), options).unwrap!
  secure = HTTP.serve_tls("127.0.0.1", 0, TLS.server_context(TLS.ServerOptions(cert_file: certs + "/server.pem", key_file: certs + "/server-key.pem")).unwrap!, HTTP.app(&handle), options).unwrap!
  puts(phase("http://127.0.0.1:#{HTTP.local_port(plain)}", clients, requests))
  puts(phase("https://localhost:#{HTTP.local_port(secure)}", clients, requests))
  # The server closes under load: each caller sends GETs until one fails. Answers came before the close (so it came
  # during the load), every caller then gets an error (none hangs), and wait returns.
  l = Load(options: HTTP.ClientOptions(timeout_ms: 20000), base: "https://localhost:#{HTTP.local_port(secure)}", requests: 0)
  callers = (1..clients).to_a.map do |_|
    Task.spawn(&until_closed, l)
  end
  Task.sleep(200)
  HTTP.close_server(secure)
  answers = 0
  wrong = 0
  for c in callers
    n = Task.await(c)
    if n < 0
      wrong = wrong + 1
    else
      answers = answers + n
    end
  end
  puts("#{answers > 0} #{wrong}")
  IO.inspect(HTTP.wait(secure))
  HTTP.close_server(plain)
  IO.inspect(HTTP.wait(plain))
end
"""


@RACE
@pytest.mark.parametrize("schedulers", ["4", "8"])
def test_http_clients_on_several_schedulers_against_one_server_with_cancels_and_a_close(tmp_path, repeats, schedulers):
    # Many client tasks on one HTTP and one HTTPS server, with cancelled callers and the server closed under load.
    # Each HTTPS call builds its system-trust context (SSL_CERT_FILE is the test CA) on whichever scheduler it runs.
    bytecode = program(tmp_path, "http_load", HTTP_LOAD)
    clients, requests = 24, 10
    for _ in range(repeats):
        env = {"SSL_CERT_FILE": os.path.join(TLS_DIR, "ca.pem")}
        result = run([*vm_command(), "--schedulers", schedulers, "--", bytecode, TLS_DIR, str(clients),
                      str(requests)], env=vm_environment(env), timeout=120)
        total = clients * requests
        assert (result.code, result.stdout, result.stderr) == (0, "%d\n%d\ntrue 0\nok()\nok()\n" % (
            total, total), "")


# A max_connections = 1 server whose one connection holds the room, with a second connection in the backlog: the
# accept loop's wait sits in the I/O thread's queue. Two waits for the close that Task.map cancels at their deadline
# leave the queue (the waiter's cancel, at N > 1 on the I/O thread), the server then closes with the accept still
# queued (the release ends it), and the backlog connection is closed with the listener, never handed out.
HTTP_QUEUED = r"""import HTTP from "std/http"

def handle(request: HTTP.Request) -> Result[HTTP.Response]
  return ok(HTTP.Response(status: 200, headers: [], body: "never".bytes))
end

def main() -> Void
  options = HTTP.ServerOptions(request_timeout_ms: 60000, idle_timeout_ms: 60000, max_connections: 1, max_body_bytes: 64)
  server = HTTP.serve("127.0.0.1", 0, HTTP.app(&handle), options).unwrap!
  port = HTTP.local_port(server)
  held = TCP.connect("127.0.0.1", port, 5000).unwrap!
  queued = TCP.connect("127.0.0.1", port, 5000).unwrap!
  Task.sleep(100)
  waits = Task.map([server, server], 2, 50) do |s|
    HTTP.wait(s)
  end
  for w in waits
    puts(w.ok?)
  end
  HTTP.close_server(server)
  IO.inspect(HTTP.wait(server))
  puts(TCP.read_line(held, 5000).ok?)
  puts(TCP.read_line(queued, 5000).ok?)
  TCP.close(held)
  TCP.close(queued)
end
"""


@RACE
@pytest.mark.parametrize("schedulers", ["1", "4"])
def test_http_waits_queued_on_the_io_thread_leave_on_cancel_and_end_at_close(tmp_path, repeats, schedulers):
    bytecode = program(tmp_path, "http_queued", HTTP_QUEUED)
    for _ in range(repeats):
        result = run([*vm_command(), "--schedulers", schedulers, "--", bytecode],
                     env=vm_environment(), timeout=60)
        assert (result.code, result.stdout, result.stderr) == (0, "false\nfalse\nok()\nfalse\nfalse\n", "")


# A handler in a turn on another scheduler when close_server cancels it ends only at the end of that turn; HTTP.wait
# waits for it, so the test that owns the server finds no task of it still running (RUNTIME-TEST-PENDING-TASKS).
HTTP_WAIT_BUSY = r"""import HTTP from "std/http"

# Connects to the port in the path to say that it started, then spins until the close of the server cancels it. Each
# round reverses 10,000 characters: real time in few steps, without parking, so the step budget of `agentica test`
# lasts seconds with or without the JIT, far past the close (a loop of additions spent it in 3.5 ms under --jit on).
def spin(request: HTTP.Request) -> Result[HTTP.Response]
  port = String.slice(request.path, 1, String.length(request.path) - 1).to_i!
  signal = try TCP.connect("127.0.0.1", port, 5000)
  text = List.repeat("ab", 5000).join("")
  n = 0
  while true
    n = n + text.reverse.length
  end
  TCP.close(signal)
  return ok(HTTP.Response(status: 200, headers: [], body: "#{n}".bytes))
end

def main() -> Void
  Test.run([
    Test.test("wait returns once a busy handler has ended") do
      started = try TCP.listen("127.0.0.1", 0)
      server = try HTTP.serve("127.0.0.1", 0, HTTP.app(&spin))
      socket = try TCP.connect("127.0.0.1", HTTP.local_port(server), 5000)
      try TCP.send(socket, "GET /#{TCP.local_port(started)} HTTP/1.1\r\nHost: x\r\n\r\n", 5000)
      signal = try TCP.accept(started, 5000)
      HTTP.close_server(server)
      waited = HTTP.wait(server)
      TCP.close(signal)
      TCP.close(socket)
      Test.eq(waited.ok?, true)
    end
  ])
end
"""


@pytest.mark.parametrize("schedulers", ["1", SCHEDULERS])
def test_http_wait_returns_after_a_handler_busy_on_another_scheduler_has_ended(tmp_path, schedulers):
    source = tmp_path / "busy_test.agc"
    source.write_text(HTTP_WAIT_BUSY, encoding="utf-8")
    result = run([vm_command()[0], "test", "--json", str(source)],
                 env=vm_environment({"AGENTICA_SCHEDULERS": schedulers}), timeout=60)
    report = json.loads(result.stdout)
    assert (result.code, report["passed"], report["failed"]) == (0, 1, 0), result.stdout
