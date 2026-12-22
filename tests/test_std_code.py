"""std/code: tests/std/code_test.agc runs its cases; here are the ones that look from outside: what is left of the
code's process when the caller ends or cancels it, and the environment of the caller."""
import json
import os
import signal
import subprocess
import time

import pytest

from tests.agentica_test import TESTS, WINDOWS, cli, host_only, run, vm_environment

POSIX = host_only(WINDOWS, "signals, sh and a pid file are POSIX")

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
  task = Task.spawn(-> { Code.run(SOURCE, timeout_ms: 60000, allow: [Code.Access.Files]) })
  while !File.stat("pid", 1000).ok?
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
  import Lib from "lib/secret"

  def main() -> Void
    puts(Lib.TEXT)
  end
AGC

def main() -> Void
  done = Code.run(SOURCE).unwrap!
  puts(done.output == "")
  puts(done.problem&.code)
  puts(Code.check(SOURCE).ok?)
  puts(Code.run(SOURCE, allow: [Code.Access.Files]).unwrap!.output)
end
"""


def test_the_std_code_tests_pass():
    result = run(cli() + ["test", "--json", str(TESTS / "std" / "code_test.agc")], env=vm_environment())
    report = json.loads(result.stdout)
    failed = [(scenario["name"], scenario["error"]) for file in report["files"] for scenario in file["scenarios"]
              if scenario["status"] != "passed"]
    assert (result.code, report["passed"], failed) == (0, 16, []), report["files"][0]["error"]


def ended(pid):
    deadline = time.monotonic() + 15
    while time.monotonic() < deadline:
        try:
            os.kill(pid, 0)
        except ProcessLookupError:
            return True
        time.sleep(0.05)
    return False


@POSIX
@pytest.mark.parametrize("how", ["cancel", "term", "kill"])
def test_no_process_and_no_file_outlives_the_caller(tmp_path, how):
    work, temporary = tmp_path / "work", tmp_path / "tmp"
    work.mkdir()
    temporary.mkdir()
    (tmp_path / "loop.agc").write_text(LOOP, encoding="utf-8")
    command = cli() + ["--no-cache", str(tmp_path / "loop.agc")] + (["cancel"] if how == "cancel" else [])
    env = vm_environment({"TMPDIR": str(temporary)})
    caller = subprocess.Popen(command, cwd=work, env=env, stdout=subprocess.PIPE, text=True)
    try:
        assert caller.stdout.readline() == "running\n"
        pid = int((work / "pid").read_text())
        if how == "cancel":
            assert caller.stdout.readline() == "cancelled\n"
        else:
            caller.send_signal(signal.SIGTERM if how == "term" else signal.SIGKILL)
        assert ended(pid)
        assert (os.listdir(work), os.listdir(temporary)) == (["pid"], [])
    finally:
        caller.kill()
        caller.wait()
        caller.stdout.close()


@POSIX
def test_a_program_of_the_code_sees_the_environment_only_with_env(tmp_path):
    (tmp_path / "env.agc").write_text(ENVIRONMENT, encoding="utf-8")
    result = run(cli() + [str(tmp_path / "env.agc")], env=vm_environment({"CALLER_SECRET": "hidden"}))
    bare, whole = result.stdout.split("--\n")
    assert result.code == 0 and "PATH=" in bare, result.stderr
    assert "CALLER_SECRET" not in bare and "CALLER_SECRET=hidden" in whole


def test_the_code_imports_files_of_the_caller_only_with_files(tmp_path):
    (tmp_path / "lib").mkdir()
    (tmp_path / "lib" / "secret.agc").write_text('TEXT = "hidden"\n', encoding="utf-8")
    (tmp_path / "import.agc").write_text(IMPORT, encoding="utf-8")
    result = run(cli() + ["import.agc"], cwd=tmp_path, env=vm_environment())
    assert result.stdout.split() == ["true", 'some("CHECK-IMPORT-IO")', "false", "hidden"], result.stderr
