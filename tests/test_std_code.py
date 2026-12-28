"""std/code: tests/std/code_test.agc runs its cases; here are the ones that look from outside: what is left of the
code's process when the caller ends or cancels it, and the environment of the caller."""
import json
import os
import signal
import subprocess
import time

import pytest

from tests.agentica_test import (TESTS, WINDOWS, Pid, cli, host_only, kill_process, process_alive, run, scaled,
                                 vm_environment, wait_until)

POSIX = host_only(WINDOWS, "signals, ps, sh and links are POSIX")

RUN = "Code.run(SOURCE, timeout_ms: 60000, allow: [Code.Access.Files])"
SESSION = """Code.enter(Code.open(timeout_ms: 60000, allow: [Code.Access.Files]).unwrap!, "#{SOURCE}\\nmain()").ok?"""

# The code writes its pid, then loops.
LOOP = """\
import Code from "std/code"

SOURCE = <<~AGC
  def main() -> Void
    File.write_text("pid", System.pid().to_s, 1000).unwrap!
    while true
      _ = 1
    end
  end
AGC

def main() -> Void
  task = Task.spawn(-> { CALL })
  while File.read_text("pid", 1000).unwrap_or("") == ""
    Task.sleep(20)
  end

  puts("running")
  IO.flush()
  if System.args() == ["cancel"]
    Task.cancel(task)
    puts("cancelled")
    IO.flush()
  end

  Task.sleep(60000)
end
"""

ENVIRONMENT = """\
import Code from "std/code"

SOURCE = <<~AGC
  def main() -> Void
    child = Process.spawn_captured("sh", ["-c", "env"]).unwrap!
    puts(Process.output(child, 5000).unwrap!.stdout)
  end
AGC

def main() -> Void
  puts(Code.run(SOURCE, allow: [Code.Access.Run]).unwrap!.output)
  puts("--")
  puts(Code.run(SOURCE, allow: [Code.Access.Run, Code.Access.Env]).unwrap!.output)
end
"""

IMPORT = """\
import Code from "std/code"

SOURCE = <<~AGC
  import Lib from "my lib/secret"

  def main() -> Void
    puts(Lib.TEXT)
    Task.spawn(&Lib.bad)
    Task.sleep(50)
  end
AGC

def main() -> Void
  done = Code.run(SOURCE).unwrap!
  puts(done.output == "")
  puts(done.problem&.code)
  puts(Code.check(SOURCE).ok?)
  crashed = Code.run(SOURCE, allow: [Code.Access.Files]).unwrap!
  puts(crashed.output)
  puts(crashed.problem&.position&.file)
end
"""


KILLED = """\
import Code from "std/code"

SOURCE = <<~AGC
  def main() -> Void
    puts("step 1")
    IO.flush()
    _ = Process.spawn("kill", ["-KILL", System.pid().to_s])
    Task.sleep(60000)
  end
AGC

def main() -> Void
  done = Code.run(SOURCE, timeout_ms: 30000, allow: [Code.Access.Run]).unwrap!
  puts([done.output.strip, "#{done.status}", "#{done.problem&.code}"].join(" "))
end
"""

LEFT = """\
import Code from "std/code"

SOURCE = <<~AGC
  def main() -> Void
    child = Process.spawn_group("sh", ["-c", "sleep 120 & echo $! > 'PID'"]).unwrap!
    Process.wait(child, 30000).unwrap!
    WRITE
    System.exit(4)
  end
AGC

def main() -> Void
  done = Code.run(SOURCE, timeout_ms: 30000, allow: [Code.Access.Run]).unwrap!
  puts("#{done.status} #{done.problem&.code} #{done.output.length}")
end
"""

LINKED = """\
import Code from "std/code"

SOURCE = "def main() -> Void\\n  puts(1)\\nend\\n"

def main() -> Void
  for allow in [[Code.Access.Files], []]
    puts("#{Code.run(SOURCE, allow: allow)}".include?("status: 0"))
  end
end
"""


def test_the_std_code_tests_pass():
    result = run(cli() + ["test", "--json", str(TESTS / "std" / "code_test.agc")], env=vm_environment())
    report = json.loads(result.stdout)
    failed = [(scenario["name"], scenario["error"]) for file in report["files"] for scenario in file["scenarios"]
              if scenario["status"] != "passed"]
    assert (result.code, report["passed"], failed) == (0, 32, []), report["files"][0]["error"]


def ended(pid):
    return wait_until(lambda: not process_alive(pid), scaled(15))


@pytest.mark.parametrize("call", [RUN, SESSION], ids=["run", "session"])
@pytest.mark.parametrize("how", ["cancel", pytest.param("term", marks=POSIX), "kill"])
def test_no_process_and_no_file_outlives_the_caller(tmp_path, how, call):
    work, temporary = tmp_path / "work", tmp_path / "tmp"
    work.mkdir()
    temporary.mkdir()
    (tmp_path / "loop.agc").write_text(LOOP.replace("CALL", call), encoding="utf-8")
    command = cli() + ["--no-cache", str(tmp_path / "loop.agc")] + (["cancel"] if how == "cancel" else [])
    env = vm_environment({"TMPDIR": str(temporary)})
    caller = subprocess.Popen(command, cwd=work, env=env, stdout=subprocess.PIPE, text=True)
    try:
        assert caller.stdout.readline() == "running\n"
        pid = Pid((work / "pid").read_text())
        if how == "cancel":
            assert caller.stdout.readline() == "cancelled\n"
        else:
            caller.send_signal(signal.SIGTERM) if how == "term" else caller.kill()
        assert ended(pid)
        assert (os.listdir(work), os.listdir(temporary)) == (["pid"], [])
    finally:
        caller.kill()
        caller.wait()
        caller.stdout.close()


# Its check takes no end: each type is twice as long as the one before.
SLOW = """\
import Code from "std/code"

def main() -> Void
  lines = (1..34).map do |n| "  x#{n} = Pair(a: x#{n - 1}, b: x#{n - 1})" end
  source = "struct Pair[A, B]\\n  a: A\\n  b: B\\nend\\n\\ndef main() -> Void\\n  x0 = 1\\n#{lines.join("\\n")}\\n  puts(x34)\\nend\\n"
  puts("ready")
  IO.flush()
  puts(CALL)
end
"""
SLOW_RUN = "Code.run(source, timeout_ms: 2000)"
SLOW_SESSION = "Code.enter(Code.open(timeout_ms: 60000).unwrap!, source)"


def children(pid):
    listed = subprocess.run(["ps", "-A", "-o", "pid=,ppid="], capture_output=True, text=True, check=True).stdout
    return [Pid(row.split()[0]) for row in listed.splitlines() if int(row.split()[1]) == pid]


@POSIX
@pytest.mark.parametrize("call", [SLOW_RUN, SLOW_SESSION], ids=["run", "session"])
def test_a_compile_ends_after_its_caller_was_killed(tmp_path, call):
    (tmp_path / "slow.agc").write_text(SLOW.replace("CALL", call), encoding="utf-8")
    caller = subprocess.Popen(cli() + ["--no-cache", str(tmp_path / "slow.agc")], env=vm_environment(),
                              stdout=subprocess.PIPE, text=True)
    found = []
    try:
        assert caller.stdout.readline() == "ready\n"
        while not found and caller.poll() is None:
            found = children(caller.pid)
        # Past the start of a session, whose first entry compiles then.
        time.sleep(1)
        caller.kill()
        assert found and ended(found[0])
    finally:
        caller.kill()
        caller.wait()
        caller.stdout.close()
        for pid in found:
            if process_alive(pid):
                kill_process(pid)


@POSIX
def test_a_program_of_the_code_sees_the_environment_only_with_env(tmp_path):
    (tmp_path / "env.agc").write_text(ENVIRONMENT, encoding="utf-8")
    result = run(cli() + [str(tmp_path / "env.agc")], env=vm_environment({"CALLER_SECRET": "hidden"}))
    bare, whole = result.stdout.split("--\n")
    assert result.code == 0 and "PATH=" in bare, result.stderr
    assert "CALLER_SECRET" not in bare and "CALLER_SECRET=hidden" in whole


@POSIX
def test_code_that_the_system_stops_is_a_problem(tmp_path):
    (tmp_path / "killed.agc").write_text(KILLED, encoding="utf-8")
    result = run(cli() + [str(tmp_path / "killed.agc")], env=vm_environment())
    assert result.stdout == 'step 1 137 some("RUNTIME-KILLED")\n', result.stderr


@POSIX
@pytest.mark.parametrize("write, expected", [
    ('IO.warn("late")', "4 none 5"),
    ('puts((1..1100).map { |_| "x" * 1000 }.join(""))', '-1 some("RUNTIME-OUTPUT-LIMIT") 1048576'),
], ids=["stderr", "too much"])
def test_code_that_leaves_a_program_with_its_streams_keeps_its_status_and_output(tmp_path, write, expected):
    pid = tmp_path / "pid"
    (tmp_path / "left.agc").write_text(LEFT.replace("PID", str(pid)).replace("WRITE", write), encoding="utf-8")
    try:
        result = run(cli() + [str(tmp_path / "left.agc")], env=vm_environment())
    finally:
        if pid.exists():
            kill_process(Pid(pid.read_text()))
    assert result.stdout == expected + "\n", result.stderr


@POSIX
def test_a_link_with_the_name_of_the_code_changes_nothing(tmp_path):
    (tmp_path / "sub").mkdir()
    (tmp_path / "sub" / "dep.agc").write_text("X = 1\n", encoding="utf-8")
    (tmp_path / "code.agc").symlink_to("sub/dep.agc")
    (tmp_path / "linked.agc").write_text(LINKED, encoding="utf-8")
    result = run(cli() + ["linked.agc"], cwd=tmp_path, env=vm_environment())
    assert result.stdout == "true\ntrue\n", result.stderr


def test_the_code_imports_files_of_the_caller_only_with_files(tmp_path):
    (tmp_path / "my lib").mkdir()
    (tmp_path / "my lib" / "secret.agc").write_text(
        'TEXT = "hidden"\n\ndef bad() -> Void\n  puts([1][3])\nend\n', encoding="utf-8")
    (tmp_path / "import.agc").write_text(IMPORT, encoding="utf-8")
    result = run(cli() + ["import.agc"], cwd=tmp_path, env=vm_environment())
    assert result.stdout.split("\n")[:-1] == [
        "true", 'some("CHECK-IMPORT-IO")', "false", "hidden", "", 'some("my lib/secret.agc")'], result.stderr


LIMITED = """\
import Code from "std/code"

def main() -> Void
  source = File.read_text(System.args()[0], 1000).unwrap!
  puts(Code.run(source, timeout_ms: LIMIT, allow: [Code.Access.Files, Code.Access.Run]))
end
"""
LIMIT = scaled(3)

CONSTANT = """\
TOTAL = (1..1_000_000_000_000).reduce(0) do |a, b| (a + b) % 7 end

def main() -> Void
  puts(TOTAL)
end
"""

# It closes its channel to the caller, so the end of the caller does not show there.
LOOP_ON = """\
def main() -> Void
  text = (1..2000).map { |_| "x" * 400 }.join("\\n")
  closed = false
  while !closed
    case Process.parent_send(text, 1)
      error(e) -> closed = e.is_a?("process.closed")
      _ -> nil
    end
  end

  TAKE
  File.write_text("pids", System.pid().to_s, 1000).unwrap!
  while true
    _ = 1
  end
end
"""
HANDLER = LOOP_ON.replace("TAKE", "_ = System.subscribe([System.Signal.Term]).unwrap!")
LOOP_ON = LOOP_ON.replace("  TAKE\n", "")

# One call of the runtime that takes no end, beside a program of the code that ignores SIGTERM.
NATIVE = """\
enum Tree
  Leaf
  Node(Tree, Tree)
end

def main() -> Void
  child = Process.spawn_captured("sh", ["-c", "trap '' TERM; echo ready; for _ in $(seq 60); do sleep 1; done"]).unwrap!
  _ = Process.read_line(child, 10000).unwrap!
  File.write_text("pids", "#{System.pid()} #{Process.pid(child).unwrap!}", 1000).unwrap!
  puts(deep() == deep())
end

def deep() -> Tree
  tree = Tree.Leaf
  for _ in 1..60
    tree = Tree.Node(tree, tree)
  end

  tree
end
"""


@POSIX
@pytest.mark.parametrize("source", [CONSTANT, LOOP_ON, HANDLER, NATIVE],
                         ids=["constant", "loop", "handler", "native"])
def test_the_time_limit_ends_the_code_after_its_caller_was_killed(tmp_path, source):
    (tmp_path / "limited.agc").write_text(LIMITED.replace("LIMIT", str(LIMIT * 1000)), encoding="utf-8")
    (tmp_path / "source.agc").write_text(source, encoding="utf-8")
    pids = tmp_path / "pids"
    caller = subprocess.Popen(cli() + ["--no-cache", "limited.agc", "source.agc"], cwd=tmp_path, env=vm_environment(),
                              stdout=subprocess.DEVNULL)
    found = []
    try:
        assert wait_until(lambda: found.extend(children(caller.pid)) or found, scaled(15))
        if source == CONSTANT:
            # Nothing tells when a constant is computed: the compile takes a small part of this.
            time.sleep(LIMIT / 2)
        else:
            assert wait_until(lambda: pids.exists() and pids.read_text(), scaled(15))
            found += [Pid(pid) for pid in pids.read_text().split() if int(pid) != found[0]]
        assert process_alive(found[0]) and caller.poll() is None
        caller.kill()
        assert all([ended(pid) for pid in found])
    finally:
        caller.kill()
        caller.wait()
        for pid in found:
            kill_process(pid)


# `hold` is one call that keeps the only scheduler, so the caller sees nothing until it ends.
HELD = NATIVE[:NATIVE.index("def main")] + """\
def main() -> Void
  source = File.read_text(System.args()[0], 1000).unwrap!
  task = Task.spawn(-> { Code.run(source, timeout_ms: LIMIT) })
  Task.sleep(700)
  puts("held")
  IO.flush()
  _ = deep() == deep()
  done = Task.await(task).unwrap!
  puts("#{done.status} #{done.problem&.code}")
end

""" + NATIVE[NATIVE.index("def deep"):].replace("1..60", "1..25")


@POSIX
@pytest.mark.parametrize("source", [CONSTANT, "def main() -> Void\n  Task.sleep(60000)\nend\n"],
                         ids=["not started", "started"])
def test_a_caller_held_past_the_deadline_still_sees_the_time_limit(tmp_path, source):
    held = 'import Code from "std/code"\n\n' + HELD.replace("LIMIT", str(LIMIT * 1000))
    (tmp_path / "held.agc").write_text(held, encoding="utf-8")
    (tmp_path / "source.agc").write_text(source, encoding="utf-8")
    caller = subprocess.Popen(cli() + ["--no-cache", "held.agc", "source.agc"], cwd=tmp_path,
                              env=vm_environment({"AGENTICA_SCHEDULERS": "1"}), stdout=subprocess.PIPE, text=True)
    found = []
    try:
        assert caller.stdout.readline() == "held\n"
        caller.send_signal(signal.SIGSTOP)
        found = children(caller.pid)
        assert found and ended(found[0])
        caller.send_signal(signal.SIGCONT)
        assert caller.stdout.read() == '-1 some("RUNTIME-TIME-LIMIT")\n'
    finally:
        caller.kill()
        caller.wait()
        caller.stdout.close()
        for pid in found:
            kill_process(pid)


def test_the_deadline_ends_only_its_process_when_it_leads_no_group():
    # A signal to the whole group would end this test too.
    child = subprocess.Popen(cli() + ["--guest", "500"], stdin=subprocess.PIPE, stdout=subprocess.DEVNULL,
                             env=vm_environment())
    try:
        assert child.wait(scaled(15)) == (143 if WINDOWS else -signal.SIGTERM)
    finally:
        child.kill()
        child.wait()
        child.stdin.close()


def test_a_deadline_that_the_runtime_would_not_apply_is_refused():
    result = run(cli() + ["--json", "--guest", "500"], env=vm_environment())
    assert (result.code, result.stderr) == (1, "agentica: --guest must be the first option\n")
