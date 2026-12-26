"""Stop signals on the VM.

A SIGTERM, SIGINT, SIGHUP, SIGUSR1 or SIGUSR2 takes the exit path: children
die, buffered file data is written, and the VM dies by the signal. SIGQUIT
takes it too and exits with 131 (no core dump). fixtures/stop-peer.py starts
the VM with chosen signal dispositions, fills a FIFO, or plays the driver of a
driven VM. A process killed by a signal has returncode -signal here (the
original test saw 128 + signal).
"""
import os
import signal
import time

import pytest

from tests.agentica_test import (FIFO_FILE_REASON, FIXTURES, PYTHON, UNDER_WINE, WINDOWS, Child, Pid, cli, compile_agc,
                                 host_only, kill_process, process_alive, run, run_vm, scaled, start_vm,
                                 stop_a_vm_that_fills_its_stdout, vm_command, vm_environment, wait_until,
                                 SKIP_HARNESS, skip, skip_if)
from tests.windows_console_support import CHILD as WINDOWS_CHILD, run_on_console
from tests.windows_support import COPY_PROGRAM

# SIGTERM, SIGINT, SIGHUP and SIGALRM are POSIX signals, so each case that sends one is host-only on Windows, and the
# reason says which case of tests/test_windows_console_stop.py sends Ctrl+Break for the same behavior. The case that
# holds a FIFO full with a second signal is host-only too: the VM refuses a named pipe as a file on Windows. The driven
# VM case needs a FIFO on POSIX only and has a Windows form. Ctrl+C through the CLI runs on both: Windows types it into
# a pseudo console, the console of the CLI, the VM and the child.

PEER = FIXTURES / "stop-peer.py"
WAIT_SECONDS = scaled(10)

STUCK_FLUSH = """\
def main() -> Void
  f = File.open(System.args()[0], "write", 5000).unwrap!
  File.write(f, "x", 1000).unwrap!
  puts("ready")
  IO.flush()
end
"""

READY_AND_SLEEP = """\
def main() -> Void
  puts("ready")
  IO.flush()
  Task.sleep(30000)
end
"""

FULL_STDOUT = """\
def main() -> Void
  line = "y"
  for _ in 0..12
    line = line + line
  end
  while true
    puts(line)
  end
end
"""

# 70 KiB: more than the 64 KiB that a Linux pipe holds, so the output is stuck there, and less than the 16 KiB pipe of
# macOS plus the 64 KiB buffer of the VM, so the program still reaches the warning there. On Windows 50 KiB fit the
# 64 KiB buffer of the stream whatever the size of the pipe (4 KiB there), so the program reaches the warning while the
# pipe is full; more would keep it printing.
STUCK_STDOUT = """\
def main() -> Void
  line = "y"
  for _ in 0..9
    line = line + line
  end
  n = 0
  while n < %d
    puts(line)
    n += 1
  end
  IO.warn("ready")
  Task.sleep(30000)
end
""" % (50 if WINDOWS else 70)


def child_program(trap="", windows=False):
    """Writes "buffered" to a file, spawns `sh` (which prints its pid, then sleeps) and waits or spins.

    With a trap the child is spawned captured, so it ignores the signals the trap names. Windows has no `sh`: with
    `windows` the program spawns, captured, the command that the arguments after the mode give (an executable, the
    code it runs and the file it writes its pid to), so the test chooses a child that ignores Ctrl+C and Ctrl+Break.
    """
    spawn = ('Process.%s("/bin/sh", ["-c", "%secho $$; exec sleep 30"], Process.Options(timeout_ms: 1000))' %
             (("spawn", "") if trap == "" else ("spawn_captured", trap)))
    if windows:
        spawn = 'Process.spawn_captured(System.args()[2], ["-c", System.args()[3], System.args()[4]], Process.Options(timeout_ms: 1000))'
    return """\
def main() -> Void
  f = File.open(System.args()[0], "write", 1000).unwrap!
  File.write(f, "buffered", 1000).unwrap!
  p = %s.unwrap!
  puts(Process.read_line(p, 5000).unwrap!)
  IO.flush()
  if System.args()[1] == "sleep"
    Task.sleep(30000)
  else
    _n = 0
    while true
      _n = _n + 1
    end
  end
end
""" % spawn


NO_FILE_FLUSH = "a flush that a FIFO holds up; " + FIFO_FILE_REASON


def gone_soon(pid):
    """True when the process ends within WAIT_SECONDS; otherwise it is killed so it cannot outlive the test."""
    if wait_until(lambda: not process_alive(pid), WAIT_SECONDS, 0.1):
        return True
    kill_process(pid)
    return False


def bytecode(text, tmp_path, name="program"):
    source = tmp_path / (name + ".agc")
    source.write_text(text, encoding="utf-8")
    path = compile_agc(source, tmp_path / (name + ".agcb"))
    os.chmod(path, 0o600)
    return path


def launch(adopt, disposition, *argv, **options):
    """The VM started by stop-peer.py with SIGHUP, SIGINT and SIGTERM set to `disposition` (default or ignore)."""
    return adopt(Child([PYTHON, PEER, "launch", disposition, *vm_command(), *argv], **options))


def check_stopped(pid, path, label):
    assert path.read_text() == "buffered", label
    assert gone_soon(pid), "%s: the child is gone" % label


def private_copy(public, tmp_path):
    """The copy of PUBLIC that a VM makes with create_private: on Windows, an access list that names only its owner."""
    code = tmp_path / "driven.agcb"
    made = run_vm(bytecode(COPY_PROGRAM, tmp_path, "copy-private"), args=[public, code], env=vm_environment(),
                  cwd=tmp_path)
    assert (made.code, made.stderr) == (0, ""), made
    return code


def check_a_driven_vm_with_stuck_standard_output(tmp_path, adopt):
    """The Windows form of the case below: no file flush waits there, so the flush that a dead driver must not wait for
    is the one of standard output, a pipe that the test holds and does not read (so it is full, not broken, when the
    driver dies). The driver is a Python process that starts the VM with --driver-pid, which Windows takes only for a
    private input (private_copy)."""
    if UNDER_WINE:
        skip(SKIP_HARNESS, "Wine gives the pipe 64 KiB, so the rows fit it and nothing is stuck")
    code = private_copy(bytecode(STUCK_STDOUT, tmp_path), tmp_path)
    driver = adopt(Child([PYTHON, PEER, "drive-inherited", *vm_command(), "--", code], capture_stderr=True,
                         read_stdout=False))
    # The pid of the driver as the driver reports it: the process of a venv's python.exe may be a launcher with the real
    # interpreter as its child, and the VM must lose its driver, not a job that holds a launcher.
    driver_pid, pid = (Pid(word) for word in driver.next_stderr_line(WAIT_SECONDS).split())
    ready = driver.next_stderr_line(WAIT_SECONDS)
    assert ready == "ready", ready
    time.sleep(0.3)
    assert process_alive(driver_pid) and process_alive(pid)
    kill_process(driver_pid)
    # Bounded below the flush limit (30 s), so a VM that waited for its flush would fail.
    bound = min(scaled(5), 25)
    if not wait_until(lambda: not process_alive(pid), bound, 0.1):
        kill_process(pid)
        pytest.fail("the VM ends within %s s after its driver" % bound)


def full_fifo(adopt, tmp_path):
    """A FIFO whose buffer is full, kept by a peer until the test ends."""
    fifo = tmp_path / "fifo"
    peer = adopt(Child([PYTHON, PEER, "fill", fifo], stdin=True))
    assert peer.next_line(WAIT_SECONDS) == "ready"
    return fifo


@host_only(WINDOWS, "SIGTERM, SIGINT and SIGHUP; Windows has Ctrl+Break, and test_ctrl_break_takes_the_exit_path in test_windows_console_stop.py checks the child, the file and the exit code")
def test_a_stop_signal_takes_the_exit_path_children_die_buffered_file_data_is_written_the_vm_dies_by_the_signal(
    tmp_path, adopt
):
    for mode, number in (("sleep", signal.SIGTERM), ("spin", signal.SIGINT), ("sleep", signal.SIGHUP),
                         ("spin", signal.SIGUSR1), ("sleep", signal.SIGUSR2)):
        path = tmp_path / ("out-%s-%d.txt" % (mode, number))
        vm = launch(adopt, "default", "--", bytecode(child_program(), tmp_path, "program-%s" % mode),
                    path, mode, capture_stderr=True)
        pid = Pid(vm.next_line(WAIT_SECONDS))
        os.kill(vm.process.pid, number)
        assert vm.wait(WAIT_SECONDS) == -number
        check_stopped(pid, path, "%s %s" % (mode, number))


@host_only(WINDOWS, "SIGQUIT does not exist on Windows")
def test_quit_takes_the_exit_path_and_exits_with_131_also_when_it_comes_twice(tmp_path, adopt):
    for count in (1, 2):
        path = tmp_path / ("out-%d.txt" % count)
        vm = launch(adopt, "default", "--", bytecode(child_program(), tmp_path, "program-%d" % count), path, "sleep",
                    capture_stderr=True)
        pid = Pid(vm.next_line(WAIT_SECONDS))
        for _ in range(count):
            os.kill(vm.process.pid, signal.SIGQUIT)
        assert vm.wait(WAIT_SECONDS) == 128 + signal.SIGQUIT
        assert gone_soon(pid), "quit %d: the child is gone" % count


@host_only(WINDOWS, "a stop signal inherited as ignored (nohup) has no Windows form")
def test_a_stop_signal_the_vm_inherited_as_ignored_stays_ignored(tmp_path, adopt):
    vm = launch(adopt, "ignore", "--", bytecode(READY_AND_SLEEP, tmp_path), capture_stderr=True)
    assert vm.next_line(WAIT_SECONDS) == "ready"
    os.kill(vm.process.pid, signal.SIGHUP)
    os.kill(vm.process.pid, signal.SIGINT)
    time.sleep(0.5)
    assert vm.process.poll() is None, "the ignored signals do not stop the VM"


# On macOS the crash used to block the stop signals of every thread (#1529).
CRASH_THEN_SLEEP = """\
def main() -> Void
  downs: Channel[String] = Channel.new(1)
  t = Task.spawn do _ = [1][5] end
  Task.monitor(t, downs) do |down| down.reason.to_s end
  downs.recv(5000).unwrap!
  puts("ready")
  IO.flush()
  Task.sleep(30000)
end
"""


@host_only(WINDOWS, "SIGTERM; Windows has Ctrl+Break, and its console handler does not depend on a thread's signal mask")
@pytest.mark.parametrize("schedulers", [1, 4])
def test_a_stop_signal_after_a_task_crash_still_stops_the_run(tmp_path, adopt, schedulers):
    vm = adopt(start_vm(bytecode(CRASH_THEN_SLEEP, tmp_path), flags=("--schedulers", str(schedulers))))
    assert vm.next_line(WAIT_SECONDS) == "ready"
    os.kill(vm.process.pid, signal.SIGTERM)
    assert vm.wait(WAIT_SECONDS) == -signal.SIGTERM


DEADLOCK = """\
def main() -> Void
  lock = Native.mutex()
  puts("ready")
  puts(lock.synchronize do Task.await(Task.spawn(-> { lock.synchronize do 1 end })) end)
end
"""


# What watches for a stop signal or for the end of the driver is no work, so it does not hide a deadlock.
@pytest.mark.parametrize("driven", [False, True], ids=["alone", "driven"])
@pytest.mark.parametrize("schedulers", ["1", "4"])
def test_a_deadlock_ends_the_run(tmp_path, schedulers, driven):
    if driven and UNDER_WINE:
        skip(SKIP_HARNESS, "a program under Wine does not see the pid of its Linux parent")
    code = bytecode(DEADLOCK, tmp_path)
    if driven and WINDOWS:
        code = private_copy(code, tmp_path)
    driver = ["--driver-pid", str(os.getpid())] if driven else []
    result = run([*vm_command(), "--schedulers", schedulers, *driver, "--", code], env=vm_environment(),
                 timeout=WAIT_SECONDS)
    assert (result.code, result.stdout) == (1, "ready\n"), result.stderr
    assert result.stderr.count("every task is waiting and nothing can wake them") == 1


def test_a_deadlock_of_a_file_that_starts_with_a_blank_line_marks_no_line(tmp_path):
    result = run([*vm_command(), "--", bytecode("\n" + DEADLOCK, tmp_path)], env=vm_environment(), timeout=WAIT_SECONDS)
    place, *rest = result.stderr.splitlines()
    assert ":1:1 error[RUNTIME-INTERNAL]" in place
    assert rest == ["every task is waiting and nothing can wake them"]


@host_only(WINDOWS, "SIGALRM does not exist on Windows")
def test_an_outside_sigalrm_keeps_its_default_action(tmp_path, adopt):
    vm = adopt(start_vm(bytecode(READY_AND_SLEEP, tmp_path)))
    assert vm.next_line(WAIT_SECONDS) == "ready"
    os.kill(vm.process.pid, signal.SIGALRM)
    assert vm.wait(WAIT_SECONDS) == -signal.SIGALRM


@host_only(WINDOWS, "SIGTERM and a shell child that traps it; Windows has no SIGTERM to ignore, so test_two_ctrl_breaks_in_a_row in test_windows_console_stop.py checks only that two breaks still end the run with 149 and stop the child")
def test_a_second_stop_signal_before_the_children_are_stopped_waits_for_them(tmp_path, adopt):
    path = tmp_path / "out.txt"
    code = bytecode(child_program("trap '' TERM; "), tmp_path)
    vm = adopt(start_vm(code, path, "sleep"))
    pid = Pid(vm.next_line(WAIT_SECONDS))
    os.kill(vm.process.pid, signal.SIGTERM)
    time.sleep(0.1)
    os.kill(vm.process.pid, signal.SIGTERM)
    assert vm.wait(WAIT_SECONDS) == -signal.SIGTERM
    assert gone_soon(pid), "the child is gone"


@host_only(WINDOWS, NO_FILE_FLUSH + "; test_ctrl_break_with_standard_output_stuck_does_not_wait_for_the_flush_limit and "
                    "test_two_ctrl_breaks_in_a_row_end_the_run_with_149_and_the_child_is_gone in "
                    "test_windows_console_stop.py check a stop with standard output stuck and a second Ctrl+Break")
def test_a_second_stop_signal_ends_a_flush_that_cannot_finish_the_first_one_waits_for_it(tmp_path, adopt):
    fifo = full_fifo(adopt, tmp_path)
    vm = launch(adopt, "default", "--", bytecode(STUCK_FLUSH, tmp_path), fifo)
    assert vm.next_line(WAIT_SECONDS) == "ready"
    time.sleep(0.3)
    os.kill(vm.process.pid, signal.SIGINT)
    time.sleep(0.5)
    assert vm.process.poll() is None, "the first signal flushes within the flush limit"
    os.kill(vm.process.pid, signal.SIGTERM)
    assert vm.wait(WAIT_SECONDS) == -signal.SIGTERM


def test_a_driven_vm_whose_driver_died_does_not_wait_for_its_flush(tmp_path, adopt):
    if WINDOWS:
        return check_a_driven_vm_with_stuck_standard_output(tmp_path, adopt)
    fifo = full_fifo(adopt, tmp_path)
    driver = adopt(Child([PYTHON, PEER, "drive", *vm_command(), "--", bytecode(STUCK_FLUSH, tmp_path), fifo]))
    pid = Pid(driver.next_line(WAIT_SECONDS))
    driver.wait(WAIT_SECONDS)
    assert gone_soon(pid), "the VM ends after its driver"


@host_only(WINDOWS, "SIGTERM; test_ctrl_break_with_standard_output_full in test_windows_console_stop.py checks the same run with Ctrl+Break")
def test_a_stop_signal_while_standard_output_is_full_ends_the_run_without_a_diagnostic(tmp_path, adopt):
    vm = adopt(start_vm(bytecode(FULL_STDOUT, tmp_path), read_stdout=False))
    status = stop_a_vm_that_fills_its_stdout(vm, lambda: os.kill(vm.process.pid, signal.SIGTERM), WAIT_SECONDS)
    assert status == -signal.SIGTERM
    assert vm.stderr_text() == ""


@host_only(WINDOWS, "SIGTERM; test_ctrl_break_with_standard_output_stuck in test_windows_console_stop.py checks the same run with Ctrl+Break")
def test_a_stop_signal_with_standard_output_stuck_does_not_wait_for_the_flush_limit(tmp_path, adopt):
    vm = adopt(start_vm(bytecode(STUCK_STDOUT, tmp_path), read_stdout=False))
    assert vm.next_stderr_line(WAIT_SECONDS) == "ready"
    time.sleep(0.3)
    start = time.monotonic()
    os.kill(vm.process.pid, signal.SIGTERM)
    assert vm.wait(WAIT_SECONDS) == -signal.SIGTERM
    assert time.monotonic() - start < min(scaled(5), 25), "the run does not wait for the reader"


def ctrl_c_through_the_cli(request, adopt, source, path):
    """Runs the program with the CLI, presses Ctrl+C where a terminal does, and returns the child's pid after the CLI
    ended.

    The CLI, the VM and the child share one console. POSIX: the session and process group of the Child, which gets
    SIGINT. Windows: a pseudo console, which gets the character 3 and sends CTRL_C_EVENT to every process on it (a
    process group made by CREATE_NEW_PROCESS_GROUP takes no Ctrl+C, and the console of pytest must not get it). The
    child writes its pid to a file there, since the test does not read the console.
    """
    if os.name != "nt":
        cli_child = adopt(Child(cli() + [source, path, "sleep"],
                                env=vm_environment(), capture_stderr=True))
        pid = Pid(cli_child.next_line(6 * WAIT_SECONDS))
        os.killpg(cli_child.process.pid, signal.SIGINT)
        cli_child.wait(WAIT_SECONDS)
        return pid
    pid_file = path.with_name("child.pid")

    def child_pid():
        text = pid_file.read_text() if pid_file.exists() else ""
        return Pid(text) if text.isdigit() else None

    # Whatever fails, the child (it sleeps 60 s) must not outlive the test; run_on_console ends the CLI itself. Once
    # the test has seen the child gone, its pid may belong to another process, so it is not killed then.
    seen_gone = []
    request.addfinalizer(lambda: child_pid() and not seen_gone and kill_process(child_pid(), pid_file))

    def press_ctrl_c(type_text):
        assert wait_until(lambda: child_pid() is not None, 6 * WAIT_SECONDS, 0.1), "the child wrote its pid"
        type_text("\x03")
        # Checked while the console is open: closing a pseudo console may end what is attached to it, and then a child
        # that the VM left alive would look gone.
        assert wait_until(lambda: not process_alive(child_pid()), WAIT_SECONDS, 0.1), "the VM ended the child"
        seen_gone.append(True)

    command = cli() + [source, path, "sleep", PYTHON, WINDOWS_CHILD, pid_file]
    status, shown = run_on_console(command, vm_environment(), WAIT_SECONDS, during=press_ctrl_c)
    assert status == 128 + signal.SIGINT, shown
    return child_pid()


@skip_if(UNDER_WINE, SKIP_HARNESS, "Wine runs the Windows binary: no /bin/sh child, no console to press Ctrl+C in")
def test_ctrl_c_through_the_cli_stops_a_child_that_ignores_the_signals_and_writes_the_file(tmp_path, adopt, request):
    path = tmp_path / "out.txt"
    source = tmp_path / "program.agc"
    source.write_text(child_program("trap '' INT TERM; ", windows=os.name == "nt"), encoding="utf-8")
    pid = ctrl_c_through_the_cli(request, adopt, source, path)
    check_stopped(pid, path, "cli")
