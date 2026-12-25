"""The functions of a native module that run on the main thread of the process (`main def`, #1475), and UI mode, the
form of a run that keeps that thread free for them (docs/vm/16-architecture.md §16.9, "The main thread").

The module is tests/fixtures/native/fake_ui.c, which asks the operating system which thread it runs on. A gate holds a
main function at will, so no case here depends on how long a call takes. Each case runs at one scheduler and at four.
"""
import json
import signal
import time

import pytest

from tests.agentica_test import TARGET_OS, WINDOWS, Child, cli, host_only, scaled, vm_environment
from tests.test_vm_native import NATIVE_CALLS, agentica, diagnostic, literal, program, shared_library

UI = """extern module "LIBRARY"
  resource Window
  ## Whether the call runs on the first thread of the process.
  main def main_here?() -> Bool
  compute def pool_here?() -> Bool
  def short_here?() -> Bool
  main def mark(n: Int) -> Int
  def marks() -> List[Int]
  main def held_item(items: List[String], index: Int) -> String
  main def window(id: Int) -> Window
  main def window_id(window: Window) -> Int
  main def use_window(window: Window) -> Void
  def windows_freed() -> Int
  def gate(on: Bool) -> Void
  def waiting() -> Int
  def most_at_once() -> Int
end

def until_waiting(n: Int) -> Void
  while waiting() < n
    Task.sleep(1)
  end
end

def here(_n: Int) -> Result[Bool]
  return ok(main_here?())
end

"""

both_counts = pytest.mark.parametrize("schedulers", ["1", "4"])


@pytest.fixture(scope="module")
def fake_ui(tmp_path_factory):
    return shared_library(tmp_path_factory, "fake_ui", *(["-Wl,-z,defs"] if TARGET_OS == "linux" else []))


def write_program(tmp_path, fake_ui, body, module=UI, name="ui.agc"):
    return program(tmp_path, (module + body).replace("LIBRARY", literal(fake_ui)), name)


def run_ui(tmp_path, fake_ui, body, schedulers, *flags, module=UI, env=None):
    path = write_program(tmp_path, fake_ui, body, module)
    return agentica("--json", "--schedulers", schedulers, *flags, path, env=env, timeout=scaled(60))


# Also from the tasks of Task.map, from a block that a builtin runs, and in each way to start a program. While the lone
# calls of the loop run nothing else is alive, which is no stall.
@NATIVE_CALLS
@both_counts
def test_every_main_def_runs_on_the_first_thread(tmp_path, fake_ui, schedulers):
    body = """def main() -> Void
  puts([main_here?(), pool_here?(), short_here?()])
  puts(Task.map([1, 2, 3, 4], 4, 5000, &here).all? do |r| r.unwrap! end)
  puts([1, 2].map do |_| main_here?() end)
  for n in 1..20
    mark(n)
  end
  puts(marks().size)
end
"""
    expected = "[true, false, false]\ntrue\n[true, true]\n20\n"
    result = run_ui(tmp_path, fake_ui, body, schedulers)
    assert (result.code, result.stdout, result.stderr) == (0, expected, "")
    compiled = tmp_path / "ui.agcb"
    assert agentica("compile", tmp_path / "ui.agc", "-o", compiled).code == 0
    result = agentica("run", "--schedulers", schedulers, "--", compiled)
    assert (result.code, result.stdout, result.stderr) == (0, expected, "")
    test = UI + 'def test_main_thread() -> Result[Void]\n  Test.assert(main_here?(), "on the first thread")\nend\n'
    path = write_program(tmp_path, fake_ui, "", test, "ui_test.agc")
    result = agentica("test", path, env={"AGENTICA_SCHEDULERS": schedulers})
    assert result.code == 0 and "1 passed" in result.stdout, result.stdout + result.stderr


# With no main def the only scheduler is the first thread, as before; a main def that nothing calls, or the test switch,
# moves it.
@NATIVE_CALLS
@pytest.mark.parametrize("declared, switch, expected", [
    ("", None, "true\n"), ("  main def main_here?() -> Bool\n", None, "false\n"), ("", "1", "false\n"),
])
def test_only_a_program_with_a_main_def_leaves_the_first_thread(tmp_path, fake_ui, declared, switch, expected):
    module = 'extern module "LIBRARY"\n%s  def short_here?() -> Bool\nend\n\n' % declared
    body = "def main() -> Void\n  puts(short_here?())\nend\n"
    result = run_ui(tmp_path, fake_ui, body, "1", module=module, env={"AGENTICA_VM_TEST_MAIN_THREAD": switch})
    assert (result.code, result.stdout, result.stderr) == (0, expected, "")


@NATIVE_CALLS
def test_deny_native_refuses_a_block_with_only_a_main_def(tmp_path, fake_ui):
    module = 'extern module "LIBRARY"\n  main def main_here?() -> Bool\nend\n\n'
    result = run_ui(tmp_path, fake_ui, "def main() -> Void\n  puts(main_here?())\nend\n", "1", "--deny-native",
                    module=module)
    assert (diagnostic(result, 2)[0], result.stdout) == ("RUNTIME-NATIVE-DENIED", "")


# While one main function waits, timers, files and other tasks go on; the calls that came meanwhile then run one at a
# time, in the order they came (with several schedulers the order of the tasks' calls is not fixed).
@NATIVE_CALLS
@both_counts
def test_main_calls_run_in_order_beside_the_other_tasks(tmp_path, fake_ui, schedulers):
    body = """def main() -> Void
  held = Task.spawn(-> { held_item(["one", "two"], 1) })
  until_waiting(1)
  queued: List[Task[Int]] = []
  for n in 1..6
    queued = queued.push(Task.spawn(&mark, n))
    Task.sleep(5)
  end
  File.write_text(System.args()[0], "written").unwrap!
  puts(File.read_text(System.args()[0]).unwrap!)
  puts([marks().size, pool_here?().to_s.size])
  gate(true)
  puts(Task.await(held))
  for t in queued
    Task.await(t)
  end
  puts([most_at_once()])
  puts(marks())
end
"""
    path = write_program(tmp_path, fake_ui, body)
    result = agentica("--schedulers", schedulers, path, tmp_path / "note.txt", timeout=scaled(60))
    *shown, marks = result.stdout.splitlines()
    assert (result.code, shown, result.stderr) == (0, ["written", "[0, 5]", "two@main", "[1]"], "")
    order = json.loads(marks)
    assert (order if schedulers == "1" else sorted(order)) == [1, 2, 3, 4, 5, 6]


# A cancelled call that runs goes on alone and its result, a resource, is freed once; one still queued never runs. An
# await with a time limit gives up without touching the call.
@NATIVE_CALLS
@both_counts
def test_a_cancelled_main_call_drops_its_result(tmp_path, fake_ui, schedulers):
    body = """def show(id: Int) -> Int
  return window_id(window(id))
end

def main() -> Void
  running = Task.spawn(&show, 1)
  until_waiting(1)
  queued = Task.spawn(&mark, 5)
  Task.sleep(20)
  puts(Task.await(running, 5))
  Task.cancel(running)
  Task.cancel(queued)
  gate(true)
  puts(mark(9))
  while windows_freed() == 0
    Task.sleep(1)
  end
  Task.sleep(20)
  puts([marks(), [windows_freed()]])
end
"""
    result = run_ui(tmp_path, fake_ui, body, schedulers)
    assert (result.code, result.stdout, result.stderr) == (0, "Await.TimedOut\n9\n[[9], [1]]\n", "")


# The arguments of a main call are read in place while other tasks allocate and the collector runs, on a thread the
# collector does not know (in the check mode a read of a young chunk that the task let go faults).
@NATIVE_CALLS
@both_counts
def test_a_main_call_reads_its_arguments_while_the_collector_runs(tmp_path, fake_ui, schedulers):
    body = """def churn(n: Int) -> Int
  t = 0
  for i in 0...n
    t += "junk-#{i}-padpadpad".size
  end
  return t
end

def reader(seed: Int) -> String
  items: List[String] = []
  for i in 0...300
    items = items.push("item-#{i}-#{seed}")
  end
  return held_item(items, 299)
end

def main() -> Void
  reading = Task.spawn(&reader, churn(100))
  until_waiting(1)
  busy = [1, 2, 3].map do |_| Task.spawn(&churn, 60000) end
  GC.start()
  for t in busy
    Task.await(t)
  end
  GC.start()
  gate(true)
  puts(Task.await(reading))
end
"""
    for young in ("off", "all") + (() if TARGET_OS == "windows" else ("check",)):
        result = run_ui(tmp_path, fake_ui, body, schedulers, env={"AGENTICA_GC_YOUNG": young})
        assert (result.code, result.stdout) == (0, "item-299-1690@main\n"), (young, result.stderr)


# The run ends the same way with a main function that never returns, and a call queued behind it.
HELD = """def boom(n: Int) -> Int
  return [1][n]
end

def main() -> Void
  Task.spawn(-> { held_item(["a"], 0) })
  until_waiting(1)
  Task.spawn(&mark, 5)
  Task.sleep(5)
  puts("ready")
  IO.flush()
%send
"""


@NATIVE_CALLS
@both_counts
@pytest.mark.parametrize("end, flags, status, code", [
    ("", [], 0, None),
    ("  System.exit(3)\n", [], 3, None),
    ("  puts(boom(7))\n", [], 1, "RUNTIME-INDEX-OUT-OF-RANGE"),
    ("  puts(Task.await(Task.spawn(&boom, 7)))\n", [], 1, "RUNTIME-TASK-CRASHED"),
    ("  n = 0\n  while n >= 0\n    n += 1\n  end\n", ["--max-steps", "300000"], 1, "RUNTIME-STEP-LIMIT"),
])
def test_the_run_ends_while_a_main_call_runs(tmp_path, fake_ui, schedulers, end, flags, status, code):
    result = run_ui(tmp_path, fake_ui, HELD % end, schedulers, *flags)
    assert (result.code, result.stdout) == (status, "ready\n"), result.stderr
    if code:
        assert diagnostic(result, status)[0] == code


# The run ends while a main call holds a window: it waits for the call, frees the window once after it, and does not
# wait for the flush limit.
@NATIVE_CALLS
@both_counts
def test_the_end_of_the_run_waits_for_a_main_call_that_holds_a_resource(tmp_path, fake_ui, schedulers):
    body = """def use(id: Int) -> Void
  use_window(window(id))
end

def main() -> Void
  gate(true)
  Task.spawn(&use, 1)
  until_waiting(2)
  puts("ready")
end
"""
    start = time.monotonic()
    result = run_ui(tmp_path, fake_ui, body, schedulers, "--flush-timeout", "20000")
    assert (result.code, result.stdout, result.stderr.splitlines()) == (0, "ready\n", ["freed after the call"])
    assert time.monotonic() - start < 20


@NATIVE_CALLS
@host_only(WINDOWS, "SIGTERM and SIGINT are POSIX signals; tests/test_windows_console_stop.py sends Ctrl+Break")
@both_counts
@pytest.mark.parametrize("number", [signal.SIGTERM, signal.SIGINT])
@pytest.mark.parametrize("held", [True, False])
def test_a_stop_signal_ends_a_run_in_ui_mode(tmp_path, fake_ui, schedulers, number, held):
    body = HELD % "  Task.sleep(30000)\n" if held else \
        'def main() -> Void\n  puts("ready")\n  IO.flush()\n  Task.sleep(30000)\nend\n'
    path = write_program(tmp_path, fake_ui, body)
    vm = Child(cli() + ["--schedulers", schedulers, str(path)], env=vm_environment())
    try:
        assert vm.next_line(scaled(20)) == "ready"
        vm.process.send_signal(number)
        assert vm.process.wait(scaled(20)) == -number
    finally:
        vm.stop()


# The table and the program must agree on the mode, whichever side has the main function.
@NATIVE_CALLS
@pytest.mark.parametrize("declared, call", [
    ("def main_here?() -> Bool", "main_here?()"),
    ("compute def main_here?() -> Bool", "main_here?()"),
    ("main def short_here?() -> Bool", "short_here?()"),
    ("main def pool_here?() -> Bool", "pool_here?()"),
])
def test_a_function_of_another_mode_is_refused_at_the_first_call(tmp_path, fake_ui, declared, call):
    module = 'extern module "LIBRARY"\n  %s\nend\n\n' % declared
    result = run_ui(tmp_path, fake_ui, "def main() -> Void\n  puts(%s)\nend\n" % call, "1", module=module)
    assert diagnostic(result, 1) == ("RUNTIME-NATIVE-SIGNATURE", (2, 3))


# Bytecode may hold any signature. The word "main" with no import of Native.call_main, so in a run with no main pool, and
# on a signature that is not a module's, ends the run and never reaches a pool that is not there.
@NATIVE_CALLS
@pytest.mark.parametrize("declared, library, old, new", [
    ("def main_here?() -> Bool", "%s_____", "module () -> Bool main_here? %s_____", "main module () -> Bool main_here? %s"),
    ("main def main_here?() -> Bool", "%s", "main module (", "main modulo ("),
])
def test_a_main_signature_in_bad_bytecode_ends_the_run(tmp_path, fake_ui, declared, library, old, new):
    source = program(tmp_path, 'extern module "%s"\n  %s\nend\n\ndef main() -> Void\n  puts(main_here?())\nend\n' % (
        literal(library % fake_ui), declared))
    compiled = tmp_path / "ui.agcb"
    assert agentica("compile", source, "-o", compiled).code == 0
    old, new = (text.replace("%s", str(fake_ui)).encode() for text in (old, new))
    code = compiled.read_bytes()
    assert code.count(old) == 1 and len(old) == len(new)
    compiled.write_bytes(code.replace(old, new))
    result = agentica("run", "--json", "--", compiled, timeout=scaled(60))
    assert diagnostic(result, 1)[0] == "RUNTIME-INTERNAL"
