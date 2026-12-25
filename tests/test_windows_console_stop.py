"""Console events and a console as standard output, on native Windows.

A VM started in its own process group takes Ctrl+Break the way a terminal gives
it (libuv reports it as SIGBREAK), and ends as a stop: children die, buffered
file data is written, the exit code is 128 + 21. Ctrl+C cannot be sent to a new
group (CREATE_NEW_PROCESS_GROUP turns it off), but libuv reports both through
one console handler, so Ctrl+Break covers that path; tests/test_vm_stop.py sends
Ctrl+C itself, typed into a pseudo console. A pseudo console (ConPTY) is the
console of the tests that write standard output and standard error to a
console, which the VM writes from a pool thread with WriteConsoleW (UTF-8 in,
UTF-16 out, a character cut by the end of one write kept for the next). The
module needs a Windows console, so it does not run under Wine.
"""
import os
import signal
import subprocess
import time

import pytest

from tests.agentica_test import (PYTHON, binary, compile_agc, scaled, start_vm, stop_a_vm_that_fills_its_stdout,
                                 vm_command, vm_environment, wait_until, host_only)
from tests.test_vm_main_thread import HELD, LOOPING, UI, assert_loop_ended
from tests.test_vm_native import literal, shared_library
from tests.test_vm_stop import FULL_STDOUT  # the same program that fills the pipe on the POSIX systems
from tests.windows_console_support import CHILD, ESCAPES, WAIT_SECONDS, kernel32, run_on_console

pytestmark = host_only(os.name != "nt", "CTRL_BREAK_EVENT and ConPTY exist on Windows only")

SIGBREAK = 21
NEW_GROUP = getattr(subprocess, "CREATE_NEW_PROCESS_GROUP", 0)

CHILD_PROGRAM = """\
def main() -> Void
  args = System.args()
  f = File.open(args[0], "write", 1000).unwrap!
  File.write(f, "buffered", 1000).unwrap!
  p = Process.spawn(args[1], ["-c", args[2]], Process.Options(timeout_ms: 1000)).unwrap!
  puts(Process.read_line(p, 5000).unwrap!)
  IO.flush()
  Task.sleep(30000)
end
"""

# 50 KiB fit the 64 KiB buffer of the stream whatever the size of the pipe (4 KiB for a Windows anonymous pipe), so the
# program reaches "ready" while the pipe is full; more would keep it printing.
STUCK_STDOUT = """\
def main() -> Void
  line = "y"
  for _ in 0..9
    line = line + line
  end
  n = 0
  while n < 50
    puts(line)
    n += 1
  end
  IO.warn("ready")
  Task.sleep(30000)
end
"""

CONSOLE_PROGRAM = """\
def main() -> Void
  puts("tty line é")
  IO.warn("tty error ü")
  puts("tty end")
end
"""

# One line of 66560 bytes, 1024 more than the 64 KiB buffer, made of the pairs "€é" (3 + 2 bytes). The buffer holds
# 65536 bytes, and 65536 % 5 = 1, so the first write ends after the first byte of a "€": the pool thread has to keep
# that byte for the next write. The cut is 1024 bytes (about two rows) before the end, so it stays on the screen.
CUT_PROGRAM = """\
def main() -> Void
  block = "€é"
  for _ in 0..9
    block = block + block
  end
  line = ""
  for _ in 0..12
    line = line + block
  end
  puts(line)
  puts("cut end")
end
"""

# A task waits for a line of the console while the program, with one pool thread, writes and reads a file. The run
# ends with main, without waiting for the read. The results go to a file, not to the console that the test reads.
CONSOLE_STDIN = """\
def reader(n: Int) -> Int
  IO.inspect(IO.gets())
  return n
end

def main() -> Void
  Task.spawn(&reader, 1)
  Task.sleep(50)
  File.write_text(System.args()[0], "x", 1000).unwrap!
  text = File.read_text(System.args()[0], 1000).unwrap!
  File.write_text(System.args()[1], "read " + text, 1000).unwrap!
end
"""

# A line typed on the console, written to a file.
CONSOLE_LINE = """\
def main() -> Void
  File.write_text(System.args()[0], IO.gets().unwrap!, 1000).unwrap!
end
"""

# Four lines typed on the console, written to a file as their UTF-8 bytes, each in brackets; the end of input shows
# as <end>.
CONSOLE_LINES = """\
def main() -> Void
  out = ""
  for _ in 0..3
    out = out + "[" + IO.gets().unwrap_or("<end>") + "]"
  end
  File.write_text(System.args()[0], out, 1000).unwrap!
end
"""

# A task waits for standard input while main waits on it: the stop signal ends the run, not the read.
WAITING_FOR_INPUT = """\
def reader(n: Int) -> Result[String]
  return IO.gets()
end

def main() -> Void
  r = Task.spawn(&reader, 1)
  IO.warn("ready")
  IO.inspect(Task.await(r))
end
"""

def bytecode(text, tmp_path, name="program"):
    source = tmp_path / (name + ".agc")
    source.write_text(text, encoding="utf-8")
    return compile_agc(source, tmp_path / (name + ".agcb"))


def alive(pid):
    """True while the process exists (SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, then a zero-wait)."""
    handle = kernel32.OpenProcess(0x00100000 | 0x1000, False, pid)
    if not handle:
        return False
    try:
        return kernel32.WaitForSingleObject(handle, 0) == 0x102
    finally:
        kernel32.CloseHandle(handle)


def start_with_child(tmp_path, adopt):
    """The VM in its own process group with a child that ignores Ctrl+Break: (the file it writes, the VM, the child pid)."""
    path = tmp_path / "out.txt"
    vm = adopt(start_vm(bytecode(CHILD_PROGRAM, tmp_path), path, PYTHON, CHILD,
                        creationflags=NEW_GROUP))
    return path, vm, int(vm.next_line(WAIT_SECONDS))


def test_ctrl_break_takes_the_exit_path_the_child_dies_buffered_file_data_is_written_and_the_exit_is_149(
    tmp_path, adopt
):
    path, vm, pid = start_with_child(tmp_path, adopt)
    vm.process.send_signal(signal.CTRL_BREAK_EVENT)
    assert vm.wait(WAIT_SECONDS) == 128 + SIGBREAK
    assert path.read_text() == "buffered"
    assert wait_until(lambda: not alive(pid), WAIT_SECONDS, 0.1), "the child is gone"


BUSY = """\
def main() -> Void
  puts("ready")
  IO.flush()
  n = 0
  while n >= 0
    n = (n + 1) % 1000
  end
end
"""


# The event reaches the VM through its loop, which one scheduler runs only between two turns.
def test_ctrl_break_ends_a_busy_program_at_one_scheduler(tmp_path, adopt):
    vm = adopt(start_vm(bytecode(BUSY, tmp_path), flags=("--schedulers", "1"), creationflags=NEW_GROUP))
    assert vm.next_line(WAIT_SECONDS) == "ready"
    vm.process.send_signal(signal.CTRL_BREAK_EVENT)
    assert vm.wait(WAIT_SECONDS) == 128 + SIGBREAK


def test_ctrl_break_with_standard_output_stuck_does_not_wait_for_the_flush_limit(tmp_path, adopt):
    vm = adopt(start_vm(bytecode(STUCK_STDOUT, tmp_path), read_stdout=False, creationflags=NEW_GROUP))
    assert vm.next_stderr_line(WAIT_SECONDS) == "ready"
    time.sleep(0.3)
    start = time.monotonic()
    vm.process.send_signal(signal.CTRL_BREAK_EVENT)
    assert vm.wait(WAIT_SECONDS) == 128 + SIGBREAK
    assert time.monotonic() - start < min(scaled(5), 25), "the run does not wait for the reader"


def test_ctrl_break_ends_a_run_with_a_main_call_running(tmp_path, tmp_path_factory, adopt):
    library = literal(shared_library(tmp_path_factory, "fake_ui"))
    text = (UI + HELD % "  Task.sleep(30000)\n").replace("LIBRARY", library)
    vm = adopt(start_vm(bytecode(text, tmp_path), creationflags=NEW_GROUP))
    assert vm.next_line(WAIT_SECONDS) == "ready"
    vm.process.send_signal(signal.CTRL_BREAK_EVENT)
    assert vm.wait(WAIT_SECONDS) == 128 + SIGBREAK


def test_ctrl_break_ends_the_loop_of_a_toolkit_and_frees_its_windows(tmp_path, tmp_path_factory, adopt):
    library = literal(shared_library(tmp_path_factory, "fake_ui"))
    text = (UI + LOOPING % ("loop", "  Task.sleep(30000)")).replace("LIBRARY", library)
    vm = adopt(start_vm(bytecode(text, tmp_path), flags=["--flush-timeout", "600000"], creationflags=NEW_GROUP))
    assert vm.next_line(WAIT_SECONDS) == "ready"
    vm.process.send_signal(signal.CTRL_BREAK_EVENT)
    assert vm.wait(WAIT_SECONDS) == 128 + SIGBREAK
    assert_loop_ended(vm.stderr_text().splitlines())


def test_standard_output_and_standard_error_on_a_console_arrive_in_order_as_text(tmp_path):
    code, shown = run_on_console([*vm_command(), "--", bytecode(CONSOLE_PROGRAM, tmp_path)], vm_environment(),
                                 WAIT_SECONDS)
    text = ESCAPES.sub("", shown)
    assert code == 0, text
    markers = ["tty line é", "tty error ü", "tty end"]
    positions = [text.find(marker) for marker in markers]
    assert -1 not in positions and positions == sorted(positions), text


def test_a_line_longer_than_the_buffer_reaches_a_console_with_no_character_cut_in_two(tmp_path):
    code, shown = run_on_console([*vm_command(), "--", bytecode(CUT_PROGRAM, tmp_path)], vm_environment(),
                                 WAIT_SECONDS)
    text = ESCAPES.sub("", shown)
    assert code == 0, text
    assert "\ufffd" not in text, "a character was cut in two"
    # Rows of the console hold 100 cells, so a run of 20 pairs is inside one row; the count of pairs is not checked,
    # since the console may drop rows that scrolled off between two of its repaints.
    assert "€é" * 20 in text, text[-400:]
    assert text.rfind("cut end") > text.rfind("€é"), text[-400:]


def test_two_ctrl_breaks_in_a_row_end_the_run_with_149_and_the_child_is_gone(tmp_path, adopt):
    _, vm, pid = start_with_child(tmp_path, adopt)
    vm.process.send_signal(signal.CTRL_BREAK_EVENT)
    time.sleep(0.1)
    vm.process.send_signal(signal.CTRL_BREAK_EVENT)
    assert vm.wait(WAIT_SECONDS) == 128 + SIGBREAK
    assert wait_until(lambda: not alive(pid), WAIT_SECONDS, 0.1), "the child is gone"


def test_ctrl_break_with_standard_output_full_ends_the_run_without_a_diagnostic(tmp_path, adopt):
    vm = adopt(start_vm(bytecode(FULL_STDOUT, tmp_path), read_stdout=False, creationflags=NEW_GROUP))
    status = stop_a_vm_that_fills_its_stdout(vm, lambda: vm.process.send_signal(signal.CTRL_BREAK_EVENT), WAIT_SECONDS)
    assert status == 128 + SIGBREAK
    assert vm.stderr_text() == ""


def test_a_task_waiting_for_a_line_of_the_console_leaves_the_one_pool_thread_to_file_calls(tmp_path):
    env = vm_environment({"UV_THREADPOOL_SIZE": "1"})
    result = tmp_path / "result.txt"
    command = [*vm_command(), "--", bytecode(CONSOLE_STDIN, tmp_path), tmp_path / "out.txt", result]
    code, shown = run_on_console(command, env, WAIT_SECONDS)
    assert code == 0, ESCAPES.sub("", shown)
    assert result.read_text() == "read x"


def test_a_line_typed_on_the_console_reaches_a_waiting_reader(tmp_path):
    result = tmp_path / "result.txt"
    code, shown = run_on_console([*vm_command(), "--", bytecode(CONSOLE_LINE, tmp_path), result],
                                 vm_environment({"UV_THREADPOOL_SIZE": "1"}), WAIT_SECONDS, typed="typed line\r")
    assert code == 0, ESCAPES.sub("", shown)
    assert result.read_text() == "typed line"


def test_non_ascii_text_typed_on_the_console_reaches_the_program_as_utf8(tmp_path):
    """The console is read as UTF-16 and handed on as UTF-8, whatever its code page, so a letter of two bytes, one of
    three and one outside the BMP (a surrogate pair) come out as on Linux. The first line is 21846 units, which a read
    of the 64 KiB buffer takes whole, but 65538 bytes in UTF-8: the last "€" is cut across two reads, and the bytes
    that do not fit wait for the next read. Ctrl+Z at the start of a line is the end of input, as it was with ReadFile,
    and the line after it is still read."""
    first = "€" * 21846
    result = tmp_path / "result.txt"
    code, shown = run_on_console([*vm_command(), "--", bytecode(CONSOLE_LINES, tmp_path), result],
                                 vm_environment(), WAIT_SECONDS, typed=first + "\rñ😀\r\x1a\rñz\r")
    assert code == 0, ESCAPES.sub("", shown)[-500:]
    assert result.read_bytes() == ("[" + first + "][ñ😀][<end>][ñz]").encode("utf-8")


def test_ctrl_break_ends_a_run_whose_task_waits_for_standard_input(tmp_path, adopt):
    vm = adopt(start_vm(bytecode(WAITING_FOR_INPUT, tmp_path), env={"UV_THREADPOOL_SIZE": "1"}, stdin=True,
                        creationflags=NEW_GROUP))
    assert vm.next_stderr_line(WAIT_SECONDS) == "ready"
    time.sleep(0.2)
    start = time.monotonic()
    vm.process.send_signal(signal.CTRL_BREAK_EVENT)
    assert vm.wait(WAIT_SECONDS) == 128 + SIGBREAK
    assert time.monotonic() - start < min(scaled(5), 25), "the run does not wait for the read"


def test_ctrl_c_ends_check_stdin_while_it_waits_for_input(tmp_path):
    """`check --stdin` reads the console through the reader thread, so the loop still takes Ctrl+C: the run ends as a
    stop at once, without waiting for the end of the input and without a read error."""
    pressed = []

    def press_ctrl_c(type_text):
        time.sleep(1)
        pressed.append(time.monotonic())
        type_text("\x03")

    command = [binary(), "check", "--stdin", tmp_path / "new.agc"]
    code, shown = run_on_console(command, vm_environment(), WAIT_SECONDS, during=press_ctrl_c)
    text = ESCAPES.sub("", shown)
    assert code == 128 + signal.SIGINT, text
    assert time.monotonic() - pressed[0] < min(scaled(5), 25), "the run does not wait for the read"
    assert "cannot read standard input" not in text
