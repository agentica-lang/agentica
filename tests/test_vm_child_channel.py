"""Both sides of the parent/child channel of the VM, on every system.

fixtures/child-channel.agc is the program; fixtures/child-channel-peer.js is the independent peer (Node): it drives
the child side, and it is the child the parent side spawns. The peer opens the channel as the VM does, one pipe per
direction at descriptors 3 and 4 (marker "3,4"). The cases that need a shell or a FIFO, and the one-socket form "3",
are in test_vm_child_channel_posix.py, together with the check that a plain child inherits nothing (the `spawning`
mode); vm/tests/process_test.c checks that, and the take itself, in C. The refusal of a descriptor that is a file or
a device is there for descriptor 3 behind "3", and here for 3 and 4 as a file behind "3,4".
"""
import json
import os

import pytest

from tests.agentica_test import (FIXTURES, Pid, compile_agc, kill_process, process_alive, run, run_vm, scaled, start_vm,
                                 vm_binary, vm_environment, wait_until)

PEER = FIXTURES / "child-channel-peer.js"
WAIT = scaled(20)

# The VM is the parent of a child that reads its channel until the end and reports its pid; the mark file is where
# the child says that it read the end of input.
PARENT_PROGRAM = """\
def main() -> Void
  args = System.args()
  p = Result.unwrap!(Process.spawn_channel(args[0], [args[1], "child", "watch", args[2]], Process.Options(timeout_ms: 5000)))
  puts(Result.unwrap!(Process.read_line(p, 5000)))
  IO.flush()
  Task.sleep(60000)
end
"""


def lines(*items):
    return "\n".join(items) + "\n"


@pytest.fixture
def bytecode(tmp_path):
    source = FIXTURES / "child-channel.agc"
    return compile_agc(source, tmp_path / (source.stem + ".agcb"))


def test_child_side_lines_partial_lines_eof_timeouts_and_no_channel(bytecode, node):
    result = run([node, PEER, vm_binary(), bytecode], timeout=scaled(120))
    assert result.code == 0, result.stderr
    answer = json.loads(result.stdout)

    assert answer["serve"]["exit"] == 0
    assert answer["serve"]["replies"] == ["echo:one\n", "echo:two\n", "echo:\n", 300006, "echo:café\n", "bye\n", ""]
    assert answer["serve"]["stdout"] == lines("sent: ok()", "sent: ok()", "sent: ok()", "sent: ok()", "sent: ok()",
                                              "ended: process: end of input", "bye: ok()")
    assert answer["cut"]["exit"] == 0
    assert answer["cut"]["stdout"] == lines('first: error("process: line cut off", kind: "process.eof")',
                                            'second: error("process: end of input", kind: "process.eof")')
    assert answer["idle"]["stdout"] == lines('first: error("process: operation timed out", kind: "process.timeout")',
                                             'second: error("process: channel is closed", kind: "process.closed")',
                                             'send: error("process: channel is closed", kind: "process.closed")')
    assert answer["idle"]["waited"] is True
    bare = lines('read: error("process: no parent channel", kind: "process.failed")',
                 'send: error("process: no parent channel", kind: "process.failed")',
                 'zero: error("process: timeout must be positive milliseconds", kind: "argument")')
    for name in ("bare", "bare_marker_only", "bare_marker_pair_only"):
        assert answer[name]["stdout"] == bare, name
    for name in ("serve", "cut", "idle", "bare", "bare_marker_only", "bare_marker_pair_only"):
        assert answer[name]["exit"] == 0, (name, answer[name]["stderr"])
    # Descriptors 3 and 4 that are a file are no channel (the one-socket form: test_vm_child_channel_posix.py).
    refused = lines('read: error("process: no parent channel", kind: "process.failed")', 'send: error("process: no parent channel", kind: "process.failed")', "ready")
    assert (answer["pinned"]["exit"], answer["pinned"]["stdout"], answer["pinned"]["content"]) == (0, refused, "")


def test_parent_side_send_read_available_close_timeouts_and_limits(bytecode, node):
    def ask(mode):
        """Run the program in `mode`; it spawns the peer as its child."""
        result = run_vm(bytecode, args=[mode, node, PEER])
        assert result.code == 0, result.stderr
        return result.stdout

    assert ask("echo") == lines(
        "send: ok()", 'read: ok("HELLO")', 'printed: ok("out:hello\\n")', 'printed again: ok("")',
        "close: ok()", 'send after close: error("process: channel is closed", kind: "process.closed")',
        'end: error("process: end of input", kind: "process.eof")', "exit: ok(0)")
    assert ask("silent") == lines(
        'first: error("process: operation timed out", kind: "process.timeout")', 'second: error("process: channel is closed", kind: "process.closed")',
        'send: error("process: channel is closed", kind: "process.closed")', 'printed: ok("")')
    assert ask("stalled") == lines(
        'send: error("process: operation timed out", kind: "process.timeout")', 'after: error("process: channel is closed", kind: "process.closed")')
    assert ask("long") == lines(
        'read: error("process: line exceeds 1048576 bytes", kind: "process.too_large")', 'again: error("process: channel is closed", kind: "process.closed")')
    assert ask("loud") == lines('read: ok("done")', 'printed: ok("noise\\n")')
    assert ask("split") == lines(
        'first: ok("one")', 'printed: ok("a")', "send: ok()", 'second: ok("two")', 'printed: ok("éb\\n")')
    assert ask("gone") == lines(
        "exit: ok(0)", 'end: error("process: end of input", kind: "process.eof")', "close: ok()", "close again: ok()")
    assert ask("plain") == lines(
        'read: error("process: the child has no channel", kind: "process.failed")', 'send: error("process: the child has no channel", kind: "process.failed")',
        'close: error("process: the child has no channel", kind: "process.failed")', "exit: ok(0)",
        'printed: ok("marker=None\\n")', 'not captured: error("process: output is not captured", kind: "process.failed")')


CANCELLED_READ_PROGRAM = """\
def reader(p: Process) -> Result[String]
  Process.channel_read_line(p, 5000)
end

def main() -> Void
  args = System.args()
  p = Process.spawn_channel(args[0], [args[1], "child", "echo"], Process.Options(timeout_ms: 5000)).unwrap!
  t = Task.spawn(&reader, p)
  Task.sleep(50)
  Task.cancel(t)
  IO.inspect(Task.await(t))
  Result.unwrap!(Process.channel_send(p, "first\\n", 2000))
  IO.inspect(Process.channel_read_line(p, 5000))
end
"""


@pytest.mark.parametrize("schedulers", ("1", "4"))
def test_a_cancelled_read_leaves_the_next_line_to_the_next_read(tmp_path, node, schedulers):
    """A cancelled channel_read_line takes nothing that comes later (#2170)."""
    source = tmp_path / "cancelled.agc"
    source.write_text(CANCELLED_READ_PROGRAM, encoding="utf-8")
    result = run_vm(compile_agc(source, tmp_path / "cancelled.agcb"), args=[node, PEER],
                    env=vm_environment({"AGENTICA_SCHEDULERS": schedulers}))
    assert result.code == 0, result.stderr
    assert result.stdout == lines('error("task: cancelled", kind: "task.cancelled")', 'ok("FIRST")')


def test_a_child_ends_when_its_parent_is_killed(tmp_path, request, adopt, node):
    """Linux and macOS: the child reads the end of input and says so in the mark file. Windows: libuv's kill-on-close
    job ends the child with the VM before it can read anything, so only its end is checked there; the end of input
    after a parent that is no libuv process is checked in vm/tests/process_test.c, with a detached leaf."""
    source = tmp_path / "parent.agc"
    source.write_text(PARENT_PROGRAM, encoding="utf-8")
    mark = tmp_path / "mark.txt"
    vm = adopt(start_vm(compile_agc(source, tmp_path / "parent.agcb"), node, PEER, mark))
    pid = Pid(vm.next_line(WAIT))
    request.addfinalizer(lambda: kill_process(pid))
    assert process_alive(pid)
    vm.process.kill()
    vm.wait(WAIT)
    assert wait_until(lambda: not process_alive(pid), WAIT, 0.1), "the child outlived its parent"
    if os.name != "nt":
        assert wait_until(mark.exists, WAIT, 0.1), "the child ended without reading the end of input"
        assert mark.read_text() == "end\n"
