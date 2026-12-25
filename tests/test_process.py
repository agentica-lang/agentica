"""Process.spawn and friends through the CLI, against a Node child and a Python one.

fixtures/process-peer.js is the child (modes echo, exit, hold, stubborn, ...); fixtures/process-peer.py (standard
library) reports argv, the environment and the working directory.
Each case writes an Agentica program, runs it with `--json` and
compares its output, or its diagnostic code taken from the last line of stderr.
"""
import json
import os
import re
import shutil
import sys
import tempfile
import time
from pathlib import Path

import pytest

from tests.agentica_test import (FIXTURES, HYPOTHESIS_SOAK, PYTHON, SLOW, TARGET_OS, Pid, agc_literal, cli, compile_agc,
                                 host_only, kill_process, process_alive, require, run, tool, vm_environment, wait_until)

try:
    from hypothesis import given, settings, strategies as st
except ImportError:  # the property test skips locally without Hypothesis and fails in CI (require)
    given = settings = st = None

PEER = FIXTURES / "process-peer.js"
PY_PEER = FIXTURES / "process-peer.py"
# The python.exe of a Windows venv is a launcher that starts the base interpreter as its child.
BASE_PYTHON = getattr(sys, "_base_executable", PYTHON)
# The grace of a captured child's stop: GRACE_MS in vm/process.c.
GRACE_SECONDS = 1.0
GRACE_SLACK = 0.05


def spawn(node, mode, extra=""):
    return '  p = Result.unwrap!(Process.spawn(%s, [%s, "%s"%s], Process.Options(timeout_ms: 5000)))\n' % (agc_literal(node), agc_literal(PEER), mode, extra)


def captured(node, mode, body, prefix=""):
    return ('%sdef main() -> Void\n  p = Result.unwrap!(Process.spawn_captured(%s, [%s, "%s"], Process.Options(timeout_ms: 5000)))\n%s\nend\n\n'
            % (prefix, agc_literal(node), agc_literal(PEER), mode, body))


def probe(node, pid):
    return ('Process.wait(Result.unwrap!(Process.spawn(%s, [%s, "probe", %s], Process.Options(timeout_ms: 5000))), 5000)'
            % (agc_literal(node), agc_literal(PEER), pid))


def program(node, mode, body, prefix="", extra=""):
    return prefix + "def main() -> Void\n" + spawn(node, mode, extra) + body + "\nend\n\n"


def cli_run(*args, env=None, cwd=None):
    return run(cli() + list(args), env=vm_environment(env), cwd=cwd)


def write(tmp_path, name, text):
    path = tmp_path / name
    path.write_text(text, encoding="utf-8")
    return path


def run_program(tmp_path, text, denied=False, limit=None, env=None):
    """Returns (result, stdout, stderr): result is None for a clean run, the diagnostic code for a failure
    that printed one (stderr then loses that last line), else the exit status."""
    args = (["--deny-run"] if denied else []) + ["--json"] + (["--max-steps", str(limit)] if limit else [])
    result = cli_run(*args, write(tmp_path, "program.agc", text), env=env)
    lines = result.stderr.strip("\n").split("\n") if result.stderr.strip("\n") else []
    problem = None
    if lines:
        try:
            problem = json.loads(lines[-1])
        except ValueError:
            pass
    if result.code == 0:
        return None, result.stdout, result.stderr
    if isinstance(problem, dict):
        return problem["code"], result.stdout, "\n".join(lines[:-1])
    return result.code, result.stdout, result.stderr


def output(tmp_path, text, expected="", env=None):
    result, out, err = run_program(tmp_path, text, env=env)
    assert result is None, err
    assert err == expected
    return out


def alive(node, pid):
    return run([node, PEER, "probe", pid.strip()]).code == 0


def test_cli_capability_guards_execution_while_check_and_help_work_without_it(tmp_path):
    node = tool("node")
    # The first node start of a test run can be slow on a cold Windows runner (virus scan), so this one waits longer.
    body = ("  puts(Result.unwrap!(Process.read_line(p, 30000)))\n  IO.inspect(System.args())\n"
            "  Result.unwrap!(Process.wait(p, 30000))")
    file = write(tmp_path, "program.agc", program(node, "args", body))
    assert tuple(cli_run("check", file)) == (0, "check ok\n", "")
    denied = cli_run("--json", "--deny-run", file, "--deny-run")
    assert denied.code == 1
    assert json.loads(denied.stderr)["code"] == "RUNTIME-UNWRAP-ERROR"
    assert tuple(cli_run(file, "--deny-run")) == (0, '[]\n["--deny-run"]\n', "")
    help_result = cli_run("help", "Process.send", "--json")
    assert help_result.code == 0
    assert json.loads(help_result.stdout)["result"] == "Result[Void]"


def test_unavailable_and_malformed_commands_return_errors_without_a_child(tmp_path):
    assert output(
        tmp_path,
        'def main() -> Void\n  IO.inspect(Result.ok?(Process.spawn("agentica-nonexistent-command-5l", [], Process.Options(timeout_ms: 1000))))\n'
        '  IO.inspect(Result.ok?(Process.spawn("", [], Process.Options(timeout_ms: 1000))))\n  nul = String.from_code(0)\n'
        '  IO.inspect(Result.ok?(Process.spawn("node", [nul], Process.Options(timeout_ms: 1000))))\nend\n\n') == "false\nfalse\nfalse\n"


def test_a_bare_command_is_searched_in_path(tmp_path):
    node = tool("node")
    name = os.path.splitext(os.path.basename(node))[0]
    text = ('def main() -> Void\n  p = Result.unwrap!(Process.spawn(%s, [%s, "args", "x"], Process.Options(timeout_ms: 5000)))\n'
            '  puts(Result.unwrap!(Process.read_line(p, 5000)))\n  Result.unwrap!(Process.wait(p, 5000))\nend\n\n'
            % (agc_literal(name), agc_literal(PEER)))
    result = cli_run(write(tmp_path, "program.agc", text))
    assert tuple(result) == (0, '["x"]\n', "")


def test_a_bare_command_is_not_looked_for_in_the_working_directory_or_an_empty_path_entry(tmp_path):
    # A runnable `tool` is in the working directory of the run: a shell script, or on Windows a copy of node.exe, which
    # needs nothing beside it (a Homebrew node needs its libnode, so it is not copied elsewhere).
    here = tmp_path / "here"
    here.mkdir()
    if os.name == "nt":
        shutil.copy(tool("node"), here / "tool.exe")
    else:
        (here / "tool").write_text("#!/bin/sh\necho 7\n")
        (here / "tool").chmod(0o755)
    text = ('def main() -> Void\n  started = Process.spawn("tool", ["-e", "console.log(7)"], Process.Options(timeout_ms: 5000))\n'
            '  puts(started.ok?)\n  if started.ok?\n    puts(Result.unwrap!(Process.read_line(started.unwrap!, 5000)))\n'
            '  end\nend\n\n')
    program_file = write(tmp_path, "program.agc", text)
    sep = os.pathsep
    # Windows spells the variable "Path"; the copy that the VM gets must replace it, not sit beside it.
    name = next((key for key in os.environ if key.upper() == "PATH"), "PATH")
    elsewhere = tmp_path / "elsewhere"  # a fixed, empty folder: nothing in the ambient PATH can answer for `tool`
    elsewhere.mkdir()
    old = str(elsewhere)

    def spawned(path):
        result = cli_run(program_file, env={name: path}, cwd=here)
        assert result.code == 0, result.stderr
        return result.stdout

    assert spawned(old) == "false\n"  # the VM adds no implicit search of the working directory
    assert spawned(sep + old) == "false\n"  # an empty PATH entry is skipped, not read as "."
    assert spawned(old + sep + sep) == "false\n"
    assert spawned(str(here) + sep + old) == "true\n7\n"  # the same file is found through PATH
    assert spawned("." + sep + old) == "true\n7\n"  # a relative entry resolves against the working directory


def test_a_name_with_a_slash_resolves_against_the_working_directory_and_a_directory_does_not_run(tmp_path):
    here = tmp_path / "here"
    (here / "bin").mkdir(parents=True)
    for runnable in [here / "tool", here / "bin" / "tool"]:
        if os.name == "nt":
            shutil.copy(tool("node"), runnable.with_name("tool.exe"))
        else:
            runnable.write_text("#!/bin/sh\necho 7\n")
            runnable.chmod(0o755)
    text = ('def show(name: String) -> Void\n'
            '  case Process.spawn(name, ["-e", "console.log(7)"], Process.Options(timeout_ms: 5000))\n'
            '    ok(p) -> puts("#{name}: #{Process.read_line(p, 5000)} #{Process.wait(p, 5000)}")\n'
            '    error(message) -> puts("#{name}: #{message}")\n  end\nend\n\n'
            'def main() -> Void\n  show("tool")\n  show("./tool")\n  show("bin/tool")\n  show("bin")\nend\n\n')
    program_file = write(tmp_path, "program.agc", text)
    name = next((key for key in os.environ if key.upper() == "PATH"), "PATH")
    elsewhere = tmp_path / "elsewhere"
    elsewhere.mkdir()
    for entries in [[str(elsewhere)], ["bin", str(elsewhere)], [".", str(elsewhere)]]:
        result = cli_run(program_file, env={name: os.pathsep.join(entries)}, cwd=here)
        found = entries[0] != str(elsewhere)
        assert tuple(result) == (0, "tool: " + ('ok("7") ok(0)' if found else "process: executable is unavailable")
                                 + '\n./tool: ok("7") ok(0)\nbin/tool: ok("7") ok(0)\n'
                                 + "bin: process: executable is unavailable\n", ""), entries


def test_arguments_with_backslashes_quotes_and_interpolation_marks_reach_the_child_unchanged(tmp_path):
    node = tool("node")
    words = ['back\\slash\\', 'say "hi"', "#{x}", "tail\\\\", "", "ñ 🙂 ^&|<>%PATH%"]
    extra = "".join(", " + agc_literal(word) for word in words)
    out = output(tmp_path, program(node, "args", "  puts(Result.unwrap!(Process.read_line(p, 5000)))\n"
                                   "  Result.unwrap!(Process.wait(p, 5000))", "", extra))
    assert json.loads(out) == words


def test_flushed_text_and_bytes_reply_before_stdin_eof_stderr_stays_separate(tmp_path):
    node = tool("node")
    body = ('  Result.unwrap!(Process.send(p, "ñ\\n", 5000))\n'
            "  puts(Result.unwrap!(Process.read_line(p, 5000)))\n"
            "  Result.unwrap!(Process.send_bytes(p, Bytes.from_list([0, 255, 10]).unwrap!, 5000))\n"
            "  IO.inspect(Process.read_bytes(p, 0, 5000))\n"
            "  IO.inspect(Process.read_bytes(p, 3, 5000))\n"
            "  IO.inspect(Process.close_stdin(p, 5000))\n"
            "  IO.inspect(Process.close_stdin(p, 5000))\n"
            '  IO.inspect(Result.ok?(Process.send(p, "x", 5000)))\n'
            "  IO.inspect(Process.read_bytes(p, 3, 5000))\n"
            "  IO.inspect(Process.wait(p, 5000))\n"
            "  Process.close(p)\n  Process.close(p)\n"
            "  IO.inspect(Result.ok?(Process.wait(p, 5000)))")
    assert output(tmp_path, program(node, "echo", body), "peer stderr\n") == \
        "ñ\nok(<Bytes 0>)\nok(<Bytes 3 00ff0a>)\nok()\nok()\nfalse\nok(<Bytes 0>)\nok(0)\nfalse\n"


def test_eof_nonzero_and_repeated_exit_waits_preserve_unread_output(tmp_path):
    node = tool("node")
    body = ("  IO.inspect(Process.wait(p, 5000))\n  IO.inspect(Process.wait(p, 5000))\n"
            "  puts(Result.unwrap!(Process.read_line(p, 5000)))\n  puts(Result.unwrap!(Process.read_line(p, 5000)))\n"
            "  IO.inspect(Result.ok?(Process.read_line(p, 5000)))")
    assert output(tmp_path, program(node, "exit", body)) == "ok(7)\nok(7)\ndone\nlast\nfalse\n"


def test_invalid_input_preserves_bytes_strict_decoding_consumes_a_complete_bad_line(tmp_path):
    node = tool("node")
    body = ("  IO.inspect(Result.ok?(Process.read_bytes(p, -1, 1000)))\n"
            "  IO.inspect(Result.ok?(Process.read_bytes(p, 1048577, 1000)))\n"
            "  IO.inspect(Result.ok?(Process.read_line(p, 0)))\n  IO.inspect(Result.ok?(Process.read_line(p, 5000)))\n"
            "  puts(Result.unwrap!(Process.read_line(p, 5000)))")
    assert output(tmp_path, program(node, "invalid", body)) == "false\nfalse\nfalse\nfalse\nvalid\n"
    body = ("  IO.inspect(Result.ok?(Process.send_bytes(p, (Bytes.from_list(List.repeat(65, 1048576)).unwrap! + \"A\".bytes), 1000)))\n"
            '  Result.unwrap!(Process.send(p, "valid\\n", 5000))\n  puts(Result.unwrap!(Process.read_line(p, 5000)))')
    assert output(tmp_path, program(node, "echo", body), "peer stderr\n") == "false\nvalid\n"


def test_streaming_exceeds_1_mib_with_concurrent_reads_and_independently_drained_stderr(tmp_path):
    node = tool("node")
    drain = ("def drain(p: Process) -> Int\n  first = Result.unwrap!(Process.read_bytes(p, 1048576, 5000))\n"
             "  second = Result.unwrap!(Process.read_bytes(p, 1048576, 5000))\n"
             "  return first.size + second.size\nend\n\n")
    assert output(tmp_path, program(
        node, "flood", "  reader = Task.spawn(&drain, p)\n  IO.inspect(Process.wait(p, 5000))\n  IO.inspect(Task.await(reader))",
        drain)) == "ok(0)\n2097152\n"
    result, out, err = run_program(tmp_path, program(node, "stderr", "  IO.inspect(Process.wait(p, 5000))"))
    assert result is None
    assert out == "ok(0)\n"
    assert len(err) == 2097152


def test_wait_retries_preserve_children_active_stream_deadlines_abort_them(tmp_path):
    node = tool("node")
    body = ("  _pid = Result.unwrap!(Process.read_line(p, 5000))\n  reader = Task.spawn(&read, p)\n  Task.sleep(100)\n"
            "  IO.inspect(Result.ok?(Process.read_line(p, 20)))\n"
            '  Result.unwrap!(Process.send(p, "exit\\n", 5000))\n'
            "  IO.inspect(Result.ok?(Task.await(reader)))\n  IO.inspect(Process.wait(p, 5000))")
    read = "def read(p: Process) -> Result[String]\n  return Process.read_line(p, 5000)\nend\n\n"
    assert output(tmp_path, program(node, "release", body, read)) == "false\nfalse\nok(3)\n"
    body = ("  _pid = Result.unwrap!(Process.read_line(p, 5000))\n  IO.inspect(Result.ok?(Process.wait(p, 20)))\n"
            '  Result.unwrap!(Process.send(p, "exit\\n", 5000))\n  IO.inspect(Process.wait(p, 5000))')
    assert output(tmp_path, program(node, "release", body)) == "false\nok(3)\n"
    assert output(tmp_path, program(
        node, "oversized", "  IO.inspect(Result.ok?(Process.read_line(p, 5000)))\n  IO.inspect(Result.ok?(Process.wait(p, 1000)))")) == \
        "false\nfalse\n"


@pytest.mark.parametrize("schedulers", ("1", "4"))
def test_poll_line_times_out_without_closing_the_child_or_losing_a_partial_line(tmp_path, schedulers):
    node = tool("node")
    body = ('  Result.unwrap!(Process.send(p, "par", 5000))\n'
            "  IO.inspect(Process.poll_line(p, 50))\n"
            '  Result.unwrap!(Process.send(p, "tial\\r\\nnext\\n", 5000))\n'
            "  IO.inspect(Process.poll_line(p, 5000))\n"
            "  IO.inspect(Process.read_bytes(p, 5, 5000))\n"
            "  Result.unwrap!(Process.close_stdin(p, 5000))\n"
            "  IO.inspect(Process.poll_line(p, 5000))\n"
            "  IO.inspect(Process.wait(p, 5000))")
    assert output(tmp_path, program(node, "echo", body), "peer stderr\n", env={"AGENTICA_SCHEDULERS": schedulers}) == (
        'error("process: operation timed out", kind: "process.timeout")\n'
        'ok("partial")\n'
        "ok(<Bytes 5 6e6578740a>)\n"
        'error("process: end of input", kind: "process.eof")\n'
        "ok(0)\n")


@pytest.mark.parametrize("schedulers", ("1", "4"))
@pytest.mark.parametrize("read", ("Process.poll_line(p, 5000)", "Process.read_line(p, 5000)",
                                  "Process.read_bytes(p, 6, 5000)"))
def test_a_cancelled_read_leaves_the_next_line_to_the_next_read(tmp_path, schedulers, read):
    """A cancelled read takes nothing that comes later (#2170): only poll_line left the reader slot before."""
    node = tool("node")
    kind = "Bytes" if "read_bytes" in read else "String"
    prefix = "def poller(p: Process) -> Result[%s]\n  %s\nend\n\n" % (kind, read)
    body = ("  t = Task.spawn(&poller, p)\n"
            "  Task.sleep(50)\n"
            "  Task.cancel(t)\n"
            "  IO.inspect(Task.await(t))\n"
            '  Result.unwrap!(Process.send(p, "first\\n", 5000))\n'
            "  IO.inspect(Process.poll_line(p, 5000))\n"
            "  Result.unwrap!(Process.close_stdin(p, 5000))\n"
            "  IO.inspect(Process.wait(p, 5000))")
    assert output(tmp_path, program(node, "echo", body, prefix), "peer stderr\n",
                  env={"AGENTICA_SCHEDULERS": schedulers}) == (
        'error("task: cancelled", kind: "task.cancelled")\n'
        'ok("first")\n'
        "ok(0)\n")


POLL_DRIVER = """\
def show(line: String) -> Void
  puts(OpenSSL.Digest.hexencode(line.bytes))
end

def main() -> Void
  args = System.args()
  p = Process.spawn(args[0], [args[1], args[2]]).unwrap!
  i = 3
  while i < args.size
    words = args[i].split(":")
    if words[0] == "p"
      case Process.poll_line(p, words[1].to_i!)
        ok(line) -> show(line)
        error(e) -> _ = e
      end

    else
      timeout = words[1].to_i!
      t = Task.spawn do
        Process.poll_line(p, timeout)
      end

      Task.sleep(words[2].to_i!)
      Task.cancel(t)
      case Task.await(t)
        ok(line) -> show(line)
        error(e) -> _ = e
      end

    end

    i += 1
  end

  while true
    case Process.poll_line(p, 10000)
      ok(line) -> show(line)
      error(e) ->
        puts("end #{e.kind}")
        break
    end

  end

end
"""

POLL_CHILD = """\
import json, sys, time
for data, delay in json.load(open(sys.argv[1])):
    sys.stdout.buffer.write(bytes.fromhex(data))
    sys.stdout.buffer.flush()
    time.sleep(delay / 1000)
"""


def poll_stream():
    text = st.text(st.characters(blacklist_categories=("Cs",), blacklist_characters="\r\n"), max_size=40)
    long = st.integers(1000, 70000).map(lambda n: "\u00e9" * (n // 2))
    lines = st.lists(st.tuples(st.one_of(text, long), st.sampled_from(["\n", "\r\n"])), max_size=12)
    return st.tuples(lines, st.one_of(st.just(""), text))


def poll_plan():
    poll = st.tuples(st.just("p"), st.integers(1, 50))
    cancelled = st.tuples(st.just("c"), st.integers(1, 5000), st.integers(0, 30))
    return st.lists(st.one_of(poll, cancelled), max_size=8)


def run_poll_plan(driver, schedulers, stream, cuts, delays, plan):
    lines, last = stream
    data = "".join(line + ending for line, ending in lines).encode() + last.encode()
    points = sorted({min(cut, len(data)) for cut in cuts} | {0, len(data)})
    chunks = [[data[a:b].hex(), delays[k % len(delays)]] for k, (a, b) in enumerate(zip(points, points[1:]))]
    with tempfile.TemporaryDirectory() as folder:
        child, spec = Path(folder) / "child.py", Path(folder) / "chunks.json"
        child.write_text(POLL_CHILD, encoding="utf-8")
        spec.write_text(json.dumps(chunks), encoding="utf-8")
        steps = [":".join(str(word) for word in step) for step in plan]
        result = run(cli() + ["run", "--", str(driver), PYTHON, str(child), str(spec)] + steps,
                     env=vm_environment({"AGENTICA_SCHEDULERS": schedulers}))
    assert result.code == 0, result.stderr
    out = result.stdout.split("\n")
    assert out[-2:] == ["end process.eof", ""], result.stdout
    got = [bytes.fromhex(word).decode() for word in out[:-2]]
    wanted = [line for line, _ in lines] + ([last] if last else [])
    cancels = sum(1 for step in plan if step[0] == "c")
    if schedulers == "1" or not cancels:
        assert got == wanted
        return
    # With several schedulers a task can be cancelled in the turn that returns its line, which Task.await then
    # reports as cancelled: that line is lost to the program, never reordered or read twice.
    rest = iter(wanted)
    assert all(line in rest for line in got), (got, wanted)
    assert len(wanted) - len(got) <= cancels


@pytest.fixture(scope="module")
def poll_driver(tmp_path_factory):
    require(given is not None, "hypothesis is required (poetry install --only test --no-root)")
    source = tmp_path_factory.mktemp("poll") / "driver.agc"
    source.write_text(POLL_DRIVER, encoding="utf-8")
    return compile_agc(source, source.with_suffix(".agcb"))


def poll_property(test):
    if given is None:
        return lambda poll_driver, schedulers: None
    # A property runs in both tiers (tests/conftest.py): a few examples in the fast one, more in the slow one.
    return settings(max_examples=(500 if HYPOTHESIS_SOAK else 200) if SLOW else 5)(given(
        stream=poll_stream(), cuts=st.lists(st.integers(0, 200000), max_size=8),
        delays=st.lists(st.integers(0, 15), min_size=1, max_size=4), plan=poll_plan())(test))


@pytest.mark.parametrize("schedulers", ("1", "4"))
@poll_property
def test_poll_line_hands_every_line_once_and_in_order_through_timeouts_and_cancels(poll_driver, schedulers, stream,
                                                                                    cuts, delays, plan):
    run_poll_plan(poll_driver, schedulers, stream, cuts, delays, plan)


@pytest.mark.parametrize("operation", (
    "Process.read_line(p, 20)",
    "Process.send_bytes(p, Bytes.from_list(List.repeat(65, 1048576)).unwrap!, 20)",
))
def test_hold_operations_abort_when_the_stream_deadline_passes(tmp_path, operation):
    node = tool("node")
    body = ("  puts(Result.unwrap!(Process.read_line(p, 5000)))\n  IO.inspect(Result.ok?(%s))\n"
            "  IO.inspect(Result.ok?(Process.wait(p, 20)))" % operation)
    result, out, _ = run_program(tmp_path, program(node, "hold", body))
    assert result is None
    lines = out.split("\n")
    lines = lines[:-1] if lines[-1] == "" else lines
    assert lines[1:] == ["false", "false"]
    assert not alive(node, lines[0])


@pytest.mark.parametrize("ending", (
    "",
    "  System.exit(4)",
    "  _ = 1 / 0",
    "  while true\n  end",
    "  task = Task.spawn(&crash, 0)\n  _n = Task.await(task)",
), ids=("clean-exit", "exit-4", "divide-by-zero", "infinite-loop", "task-crash"))
def test_every_way_a_run_ends_kills_and_reaps_its_children(tmp_path, ending):
    node = tool("node")
    result, out, _ = run_program(
        tmp_path,
        program(node, "hold", "  puts(Result.unwrap!(Process.read_line(p, 5000)))\n" + ending,
                "def crash(n: Int) -> Int\n  return 1 / 0\nend\n\n"),
        limit=100 if "while" in ending else None)
    assert re.search(r"\A[0-9]+\n\Z", out)
    if "crash" in ending:
        assert result == "RUNTIME-TASK-CRASHED"
    assert not alive(node, out)


def test_a_stubborn_hold_is_reaped_after_close(tmp_path):
    node = tool("node")
    result, out, _ = run_program(tmp_path, captured(node, "stubborn", "  puts(Result.unwrap!(Process.read_line(p, 5000)))"))
    assert result is None
    assert re.search(r"\A[0-9]+\n\Z", out)
    assert not alive(node, out)


def test_closing_a_plain_child_returns_only_after_it_is_gone_even_when_it_ignores_sigterm(tmp_path):
    node = tool("node")
    body = ("  pid = Result.unwrap!(Process.read_line(p, 5000))\n  Process.close(p)\n  IO.inspect(%s)" % probe(node, "pid"))
    assert output(tmp_path, program(node, "stubborn", body)) == "ok(1)\n"


def python_child(mode, words=(), dir=None, timeout=5000, kind="spawn_captured"):
    """Program text that starts the Python peer in `mode` (with `kind` in `dir`, else plain) and prints its first
    line."""
    arguments = ", ".join([agc_literal(PY_PEER), '"%s"' % mode] + [agc_literal(word) for word in words])
    chdir = ", chdir: %s" % agc_literal(dir) if dir else ""
    start = "Process.%s(%s, [%s], Process.Options(timeout_ms: %d%s))" % (
        kind if dir else "spawn", agc_literal(PYTHON), arguments, timeout, chdir)
    return ('def main() -> Void\n  started = %s\n  if !started.ok?\n    puts("not started")\n    return\n  end\n'
            '  p = Result.unwrap!(started)\n  puts(Result.unwrap!(Process.read_line(p, 5000)))\n'
            '  Process.close(p)\nend\n\n' % start)


WORDS = ["back\\slash\\", 'say "hi"', "#{x}", "tail\\\\", "", "ñ 🙂 ^&|<>%PATH%", "two  spaces", "-", "--deny-run"]


def test_arguments_reach_an_independent_python_child_unchanged(tmp_path):
    out = output(tmp_path, python_child("args", WORDS))
    assert json.loads(out) == WORDS


@pytest.mark.parametrize("kind", ["spawn", "spawn_captured", "spawn_channel"])
def test_the_child_starts_in_the_chdir_folder_and_a_bad_one_is_an_error(tmp_path, kind):
    directory = tmp_path / "dir ñ 🙂"
    directory.mkdir()
    out = output(tmp_path, python_child("cwd", dir=str(directory), kind=kind))
    assert os.path.samefile(out.strip("\n"), directory)
    (tmp_path / "file").write_text("x")
    for bad in (tmp_path / "file", tmp_path / "missing"):
        assert output(tmp_path, python_child("cwd", dir=str(bad), kind=kind)) == "not started\n"


def test_the_spawns_leave_out_the_timeout_and_the_directory(tmp_path):
    peer = "%s, [%s, " % (agc_literal(PYTHON), agc_literal(PY_PEER))
    body = ('def main() -> Void\n  a = Result.unwrap!(Process.spawn(%s"args", "x"]))\n'
            '  puts(Result.unwrap!(Process.read_line(a, 5000)))\n  Process.close(a)\n'
            '  c = Result.unwrap!(Process.spawn_captured(%s"cwd"]))\n'
            '  puts(Result.unwrap!(Process.read_line(c, 5000)))\n  Process.close(c)\n'
            '  d = Result.unwrap!(Process.spawn_channel(%s"cwd"]))\n'
            '  puts(Result.unwrap!(Process.read_line(d, 5000)))\n  Process.close(d)\nend\n\n' % (peer, peer, peer))
    lines = output(tmp_path, body).split("\n")
    assert json.loads(lines[0]) == ["x"]
    assert os.path.samefile(lines[1], os.getcwd()) and os.path.samefile(lines[2], os.getcwd())


def test_the_child_environment_is_inherited_without_the_vm_private_entries(tmp_path):
    # Windows names are case-insensitive, so a differently cased private name must go too; elsewhere it is another variable.
    channel = "Agentica_Channel" if TARGET_OS == "windows" else "AGENTICA_CHANNEL"
    # Only "3,4" (and on POSIX the one-socket "3") would be adopted as a channel (vm/duplex.c,
    # agc_parent_take); the child must not see the name at all. The metrics values are ones that would start nothing if a child did see them.
    env = {"PROBE_TEXT": "ñ 🙂 = x", channel: "7", "AGENTICA_VM_METRICS": "0",
           "AGENTICA_VM_METRICS_FILE": "/nonexistent/agentica-metrics-must-not-open"}
    shown = json.loads(output(tmp_path, python_child("env"), env=env))
    assert shown["PROBE_TEXT"] == "ñ 🙂 = x"
    private = {"AGENTICA_CHANNEL", "AGENTICA_VM_METRICS", "AGENTICA_VM_METRICS_FILE"}
    assert not private.intersection(name.upper() for name in shown)


def test_a_very_long_argument_is_an_error_where_the_system_limits_the_command_line_else_it_arrives(tmp_path):
    word = "x" * 40000
    text = ('def main() -> Void\n  p = Process.spawn(%s, [%s, "args", %s], Process.Options(timeout_ms: 5000))\n  puts(p.ok?)\n'
            '  if p.ok?\n    puts(String.length(Result.unwrap!(Process.read_line(p.unwrap!, 5000))))\n'
            '    Process.close(p.unwrap!)\n  end\nend\n\n' % (agc_literal(PYTHON), agc_literal(PY_PEER), agc_literal(word)))
    out = output(tmp_path, text)
    # CreateProcess takes at most 32767 characters of command line; Linux and macOS take a word this size.
    assert out == ("false\n" if TARGET_OS == "windows" else "true\n%d\n" % (len(word) + 4))


def test_a_file_that_cannot_run_is_an_error_and_the_next_spawn_still_works(tmp_path):
    bad = tmp_path / "bad.exe"
    bad.write_text("#!/nonexistent/interpreter\n")
    bad.chmod(0o755)
    text = ('def main() -> Void\n  IO.inspect(Result.ok?(Process.spawn(%s, [], Process.Options(timeout_ms: 5000))))\n%s'
            % (agc_literal(bad), "  puts(Result.unwrap!(Process.read_line(Result.unwrap!(Process.spawn(%s, [%s, \"args\"], Process.Options(timeout_ms: 5000))), 5000)))\nend\n\n"
               % (agc_literal(PYTHON), agc_literal(PY_PEER))))
    assert output(tmp_path, text) == "false\n[]\n"


def streams_to(count, out, err, command=None, read="Process.read_line(p, 5000)"):
    """Program text that starts the Python peer in streams mode with `out` and `err` (Agentica expressions) as the
    files, then prints `read` and the exit code, or the error of the spawn."""
    start = 'Process.spawn(%s, [%s, "streams", "%d"], Process.Options(timeout_ms: 5000, out: %s, err: %s))' % (
        command or agc_literal(PYTHON), agc_literal(PY_PEER), count, out, err)
    return ('def main() -> Void\n  started = %s\n  if !started.ok?\n    puts(started.message)\n    return\n  end\n'
            '  p = started.unwrap!\n  IO.inspect(%s)\n  IO.inspect(Process.wait(p, 5000))\n'
            '  Process.close(p)\nend\n\n' % (start, read))


def test_out_and_err_send_the_streams_to_files_created_or_truncated(tmp_path):
    out, err = tmp_path / "out.txt", tmp_path / "err.txt"
    err.write_bytes(b"older and longer content\n")
    count = 3 * 1048576  # past the 1 MiB that a pipe read or a captured stream keeps
    text = streams_to(count, agc_literal(out), agc_literal(err))
    assert output(tmp_path, text) == 'error("process: end of input", kind: "process.eof")\nok(0)\n'
    assert out.read_bytes() == b"o" * count
    assert err.read_bytes() == b"err\n"
    if TARGET_OS != "windows":
        mask = os.umask(0)
        os.umask(mask)
        assert out.stat().st_mode & 0o777 == 0o666 & ~mask
    # One file named twice, in two spellings, is one descriptor: the streams follow each other as with `> f 2>&1`.
    both = tmp_path / "both.txt"
    output(tmp_path, streams_to(4, agc_literal(both), agc_literal(os.path.join(str(tmp_path), ".", "both.txt"))))
    assert both.read_bytes() == b"oooo" + b"err\n"
    # Only err: stdout stays the pipe that the program reads.
    err.unlink()
    text = streams_to(4, '""', agc_literal(err), read="Process.read_bytes(p, 8, 5000)")
    assert output(tmp_path, text) == "ok(<Bytes 4 6f6f6f6f>)\nok(0)\n"
    assert err.read_bytes() == b"err\n"


@pytest.mark.parametrize("kind", ["spawn_captured", "spawn_channel"])
def test_out_and_err_are_only_for_process_spawn(tmp_path, kind):
    target = tmp_path / "out.txt"
    for field in ("out", "err"):
        text = ('def main() -> Void\n  started = Process.%s(%s, [%s, "args"], Process.Options(%s: %s))\n'
                '  puts(started.message)\nend\n\n' % (kind, agc_literal(PYTHON), agc_literal(PY_PEER), field,
                                                       agc_literal(target)))
        assert output(tmp_path, text) == "process: out and err need Process.spawn\n"
    assert not target.exists()


def test_options_layout_matches_the_vm_reader():
    """vm/process.c reads Process.Options by position (OPTION_*): the catalog's field order must be the same."""
    root = FIXTURES.parent.parent
    catalog = (root / "compiler/catalog/builtins_data.agc").read_text(encoding="utf-8")
    record = re.search(r'name: "Process\.Options",\n    fields: \[(.*?)\n    \],', catalog, re.S).group(1)
    fields = re.findall(r'name: "([a-z_]+)"', record)
    reader = (root / "vm/process.c").read_text(encoding="utf-8")
    names = re.search(r"enum \{ (OPTION_[A-Z_, ]+) \};", reader).group(1).split(", ")
    assert names[-1] == "OPTION_FIELDS"
    assert [name.removeprefix("OPTION_").lower() for name in names[:-1]] == fields


def test_an_out_or_err_file_that_cannot_be_opened_is_an_error_and_no_child_runs(tmp_path):
    late = tmp_path / "late.txt"
    for out, err, expected in [
        (agc_literal(tmp_path), '""', "process: out does not refer to a regular file"),
        ('""', agc_literal(tmp_path / "no-such-dir" / "err.txt"), "process: cannot open the err file"),
        ('"a" + String.from_code(0)', '""', "process: out and err cannot contain NUL"),
    ] + ([(agc_literal(r"\\.\NUL"), '""', "process: out does not refer to a regular file"),
          ('""', agc_literal("//?/" + str(tmp_path / "err.txt")), "process: err does not refer to a regular file")]
         if TARGET_OS == "windows" else []):
        assert output(tmp_path, streams_to(1, out, err)).startswith(expected + "\n")
    # A spawn refused for its command opens no file.
    text = streams_to(1, agc_literal(late), '""', command='"agentica-no-such-command-7h"')
    assert output(tmp_path, text) == "process: executable is unavailable\n"
    assert not late.exists()
    result = cli_run("--deny-fs", write(tmp_path, "program.agc", streams_to(1, agc_literal(late), '""')))
    assert result.stdout == "denied: --deny-fs turns off file access\n" and not late.exists()


@host_only(TARGET_OS == "windows", "Windows has no process groups that a stop signals; pgroup stops the child alone")
@pytest.mark.parametrize("start", ['Process.spawn(%s, [%s, "family"], Process.Options(timeout_ms: 5000, pgroup: %s))',
                                   'Process.spawn_captured(%s, [%s, "family"], Process.Options(timeout_ms: 5000, pgroup: %s))'],
                         ids=["spawn", "captured"])
def test_closing_a_child_started_with_pgroup_stops_its_own_children(tmp_path, start):
    """The Python peer starts a grandchild and waits. With pgroup, close signals the child's whole process group
    (SIGKILL for spawn, SIGTERM for spawn_captured), so the grandchild ends too; without it the grandchild outlives
    the close."""
    def grandchild(group):
        text = ('def main() -> Void\n  p = Result.unwrap!(%s)\n  puts(Result.unwrap!(Process.read_line(p, 5000)))\n'
                '  Process.close(p)\nend\n\n' % (start % (agc_literal(PYTHON), agc_literal(PY_PEER), group)))
        return Pid(output(tmp_path, text).strip())

    left = grandchild("false")
    try:
        assert process_alive(left)
    finally:
        kill_process(left)
    pid = grandchild("true")
    try:
        assert wait_until(lambda: not process_alive(pid))
    finally:
        kill_process(pid)


# At one scheduler a native call holds the loop, so nothing reaps the child: the signal and the close meet a zombie.
ENDED_PROGRAM = """\
extern "%s"
  def usleep(us: C.UInt32) -> C.Int32
end

def main() -> Void
  met = 0
  for _ in 1..40
    p = Process.spawn_captured("true", [], Process.Options(timeout_ms: 5000, pgroup: true)).unwrap!
    _ = usleep(5000)
    if Process.pid(p).ok?
      met += 1
      Process.signal_group(p, System.Signal.Term).unwrap!
    end
    Process.close(p)
  end
  puts(met > 0)
end
"""


@host_only(TARGET_OS == "windows", "Windows has no process groups and no usleep")
def test_a_group_child_that_has_just_ended_takes_a_signal_and_a_close(tmp_path):
    library = "libSystem.B.dylib" if TARGET_OS == "darwin" else "libc.so.6"
    result = cli_run("--schedulers", "1", write(tmp_path, "ended.agc", ENDED_PROGRAM % library))
    assert (result.code, result.stdout) == (0, "true\n"), result.stderr


def stopped_family(tmp_path, ending, *mode):
    """Starts the Python peer in family mode as a captured pgroup child, prints its grandchild's pid and the
    CLOCK_MONOTONIC time in ns, then closes it and returns at once, or just returns: either way the end of the run
    comes inside the child's 1 s grace. Gives the pid and the ns from that time to the end of the run."""
    stop = "  Process.close(p)\n" if ending == "close" else ""
    words = ", ".join(agc_literal(word) for word in ("family",) + mode)
    text = ('def main() -> Void\n  p = Result.unwrap!(Process.spawn_captured(%s, [%s, %s], Process.Options(timeout_ms: 5000, pgroup: true)))\n'
            '  puts(Result.unwrap!(Process.read_line(p, 5000)))\n  puts(Time.monotonic_ns())\n%send\n\n'
            % (agc_literal(PYTHON), agc_literal(PY_PEER), words, stop))
    pid, mark = output(tmp_path, text).split()
    return Pid(pid), time.clock_gettime_ns(time.CLOCK_MONOTONIC) - int(mark)


@host_only(TARGET_OS == "windows", "Windows has no process groups that a stop signals; pgroup stops the child alone")
@pytest.mark.parametrize("ending", ["close", "end of run"])
def test_a_pgroup_descendant_that_ignores_sigterm_gets_sigkill_after_the_grace(tmp_path, ending):
    """The captured child dies of the SIGTERM at once, but its grandchild ignores it: when the grace is over, the group
    gets SIGKILL although its leader was already reaped."""
    pid, _ = stopped_family(tmp_path, ending, "stubborn")
    try:
        assert wait_until(lambda: not process_alive(pid))
    finally:
        kill_process(pid)


@host_only(TARGET_OS == "windows", "Windows has no process groups that a stop signals; pgroup stops the child alone")
@pytest.mark.parametrize("ending", ["close", "end of run"])
def test_a_pgroup_descendant_gets_the_whole_grace_after_its_leader_is_reaped(tmp_path, ending):
    """The grandchild takes 100 ms on SIGTERM, then writes a marker: the end of the run waits for it within the grace
    instead of sending SIGKILL once the leader is reaped. A loaded host may not run the grandchild's handler within the
    grace (#2221): then the stop must have lasted the whole grace."""
    marker = tmp_path / "marker"
    pid, stop_ns = stopped_family(tmp_path, ending, "slow", str(marker))
    try:
        if marker.exists():
            assert marker.read_text() == "done"
        else:
            assert stop_ns / 1e9 >= GRACE_SECONDS - GRACE_SLACK, stop_ns
    finally:
        kill_process(pid)


PID_PROGRAM = """\
def main() -> Void
  p = Process.spawn_captured(%s, [%s], Process.Options(timeout_ms: 5000)).unwrap!
  puts(Process.pid(p).unwrap!)
  puts(Process.read_line(p, 5000).unwrap!)
  Process.close_stdin(p, 5000).unwrap!
  puts(Process.wait(p, 5000).unwrap!)
  case Process.pid(p)
    ok(pid) -> puts("still #{pid}")
    error(e) -> puts("#{e.kind}: #{e.message}")
  end

  Process.close(p)
  case Process.pid(p)
    ok(pid) -> puts("still #{pid}")
    error(e) -> puts(e.kind)
  end
end
"""

# The OS pid: an MSYS2 Python's os.getpid() is its own number, not the Windows one.
PID_CHILD = """\
import ctypes, os, sys
try:
    pid = ctypes.CDLL("kernel32.dll").GetCurrentProcessId()
except (OSError, AttributeError):
    pid = os.getpid()
print(pid, flush=True)
sys.stdin.readline()
"""


@pytest.mark.parametrize("schedulers", ["1", "4"])
def test_process_pid_is_the_childs_own_pid_until_it_is_reaped(tmp_path, schedulers):
    child = write(tmp_path, "child.py", PID_CHILD)
    program = PID_PROGRAM % (agc_literal(BASE_PYTHON), agc_literal(str(child)))
    result = cli_run("--schedulers", schedulers, write(tmp_path, "pid.agc", program))
    assert result.code == 0, result.stderr
    ours, theirs, status, exited, closed = result.stdout.splitlines()
    assert int(ours) > 0 and ours == theirs
    assert status == "0"
    assert exited == "process.failed: process: the child has exited"
    assert closed == "process.closed"


# Its child holds the standard streams until the file STOP exists, also after the peer has ended with status 4.
LEAVES_ONE_BEHIND = """\
import subprocess, sys
code = '''
import os, sys, time
end = time.monotonic() + 120
while not os.path.exists(sys.argv[1]) and time.monotonic() < end:
    time.sleep(0.05)
'''
subprocess.Popen([sys.executable, "-c", code, sys.argv[1]], stdin=subprocess.DEVNULL, stdout=sys.stdout,
                 stderr=sys.stderr)
sys.stderr.write("e" * 300000)
sys.stderr.flush()
sys.exit(4)
"""


@pytest.mark.parametrize("schedulers", ["1", "4"])
def test_wait_gives_the_status_and_the_stderr_of_a_program_whose_child_holds_its_streams(tmp_path, schedulers):
    child = write(tmp_path, "child.py", LEAVES_ONE_BEHIND)
    stop = tmp_path / "stop"
    program = ("def main() -> Void\n"
               "  p = Process.spawn(%s, [%s, %s]).unwrap!\n"
               "  puts(Process.wait(p, 30000))\n"
               "  Process.close(p)\n"
               "end\n" % tuple(agc_literal(str(word)) for word in (BASE_PYTHON, child, stop)))
    try:
        result = cli_run("--schedulers", schedulers, write(tmp_path, "left.agc", program))
    finally:
        stop.touch()
    assert (result.code, result.stdout) == (0, "ok(4)\n")
    assert result.stderr == "e" * 300000


# The child starts a line on its channel, fills its standard error, and after a word from the parent ends the line. By
# its exit the line is out, so a few looks find it: each look alone would bring only 4096 bytes of it.
CUT_CHANNEL = """\
LINE = 60_000
LOOKS = 5

def main() -> Void
  return child() if System.args() == ["child"]

  p = Process.spawn_channel(System.executable(), [System.program_name(), "child"]).unwrap!
  if System.args() == ["away"]
    while Process.read_bytes(p, 0, 30000).ok?
      Task.sleep(5)
    end
  end

  puts(read(p))
  Process.send(p, "go\\n", 30000).unwrap!
  puts(Process.wait(p, 30000))
  puts(look(p))
  puts(look(p))
  puts(look(p))
  Process.close(p)
end

def child() -> Void
  Process.parent_send("part", 30000).unwrap!
  IO.warn((1..1100).map { |_| "e" * 1000 }.join(""))
  _ = IO.gets()
  Process.parent_send("#{"x" * LINE}\\nlast\\n", 30000).unwrap!
end

def look(p: Process) -> String
  for _ in 1...LOOKS
    line = read(p)
    return line if line != "process.too_large"

    Task.sleep(300)
  end

  read(p)
end

def read(p: Process) -> String
  case Process.channel_read_line(p, 30000)
    ok(line) -> "#{line.slice(0, 4)} #{line.length}"
    error(e) -> e.kind
  end
end
"""


@pytest.mark.parametrize("schedulers", ["1", "4"])
@pytest.mark.parametrize("reader", ["waiting", "away"])
def test_the_channel_is_read_on_after_the_standard_error_passed_its_limit(tmp_path, schedulers, reader):
    program = write(tmp_path, "cut.agc", CUT_CHANNEL)
    result = cli_run("--schedulers", schedulers, program, reader)
    assert result.code == 0, result.stderr
    assert result.stdout.splitlines() == ["process.too_large", "ok(0)", "part 60004", "last 4", "process.eof"]


# Closes its streams, then runs until the end of its input.
CLOSES_ITS_STREAMS = """\
import os
os.write(1, b"out\\n")
os.write(2, b"err\\n")
os.close(2)
os.close(1)
os.read(0, 1)
os._exit(3)
"""


@pytest.mark.parametrize("schedulers", ["1", "4"])
def test_output_has_the_status_once_the_program_ended_and_none_while_it_runs(tmp_path, schedulers):
    child = write(tmp_path, "child.py", CLOSES_ITS_STREAMS)
    program = ("def main() -> Void\n"
               "  p = Process.spawn_captured(%s, [%s]).unwrap!\n"
               "  puts(Process.read_line(p, 30000))\n"
               "  puts(Process.read_bytes(p, 1, 30000).unwrap!.empty?)\n"
               "  puts(Process.output(p, 300))\n"
               "  Process.close_stdin(p, 5000).unwrap!\n"
               "  puts(Process.output(p, 30000))\n"
               "  Process.close(p)\n"
               "end\n" % (agc_literal(BASE_PYTHON), agc_literal(str(child))))
    result = cli_run("--schedulers", schedulers, write(tmp_path, "output.agc", program))
    assert result.code == 0, result.stderr
    kept = 'ok(Process.Output(stdout: "", stderr: "err\\n", truncated: false, status: %s, closed: true))'
    assert result.stdout.splitlines() == [
        'ok("out")', "true", kept % "none", kept % "some(3)"]


@pytest.mark.parametrize("schedulers", ["1", "4"])
def test_output_gives_what_came_when_the_program_ended_and_its_child_holds_its_streams(tmp_path, schedulers):
    child = write(tmp_path, "child.py", LEAVES_ONE_BEHIND)
    stop = tmp_path / "stop"
    program = ("def main() -> Void\n"
               "  p = Process.spawn_captured(%s, [%s, %s]).unwrap!\n"
               "  puts(Process.wait(p, 30000))\n"
               "  show(p, 300)\n"
               "  File.write_text(%s, \"\", 5000).unwrap!\n"
               "  show(p, 30000)\n"
               "  Process.close(p)\n"
               "end\n\n"
               "def show(p: Process, timeout_ms: Int) -> Void\n"
               "  out = Process.output(p, timeout_ms).unwrap!\n"
               "  puts(\"#{out.stderr.length} #{out.truncated} #{out.status} #{out.closed}\")\n"
               "end\n" % tuple(agc_literal(str(word)) for word in (BASE_PYTHON, child, stop, stop)))
    try:
        result = cli_run("--schedulers", schedulers, write(tmp_path, "left.agc", program))
    finally:
        stop.touch()
    assert result.code == 0, result.stderr
    assert result.stdout.splitlines() == ["ok(4)", "300000 false some(4) false", "300000 false some(4) true"]
