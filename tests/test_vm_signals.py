"""System.subscribe: OS signals as values on a channel (issue #1477), and sending them (issue #1478).

The peer is this test: it starts the VM, sends the signals with os.kill and reads what the program prints. Each case
runs at one scheduler and at four, where the I/O thread takes the signal and a scheduler delivers it. Windows has no
subscription: System.subscribe returns a system.signal error there, which the last case checks.
"""
import os
import signal
import socket
import subprocess
import time

import pytest

from tests.agentica_test import FIXTURES, PYTHON, TARGET_OS, WINDOWS, Child, compile_agc, compile_text, host_only, scaled, start_vm, vm_binary, vm_command, vm_environment

WAIT_SECONDS = scaled(10)
POSIX = "System.subscribe needs POSIX signals; on Windows it returns a system.signal error, which " \
        "test_subscribe_answers_on_every_system checks"
SCHEDULERS = pytest.mark.parametrize("schedulers", [1, 4])

# Waits in the way its first argument names, with a Term delivered meanwhile, then receives it. `channel` waits on the
# signal channel itself with a far deadline, so the scheduler sleeps in the loop until the signal wakes it.
WAITS = """\
def wait(ch: Channel[System.Signal], mode: String, python: String) -> Void
  case mode
    "running" ->
      _n = 0
      while ch.empty?
        _n += 1
      end

    "sleeping" -> Task.sleep(1500)
    "process" ->
      p = Process.spawn(python, ["-c", "import time; time.sleep(1.5)"]).unwrap!
      Process.wait(p, 10000).unwrap!
    "deadline" ->
      while !ch.recv(1).ok?
        Task.sleep(0)
      end

      puts("got System.Signal.Term")
    _ -> nil
  end

end

def main() -> Void
  args = System.args()
  ch = System.subscribe([System.Signal.Term]).unwrap!
  puts("ready")
  IO.flush()
  wait(ch, args[0], args[1])
  if args[0] != "deadline"
    puts("got #{ch.recv(60000).unwrap!}")
  end

  puts(ch.recv(0).message)
end
"""

# Two tasks subscribed to Term, one of them to Usr1 too: each prints what it receives, prefixed by its name.
TWO_TASKS = """\
def listen(name: String, signals: List[System.Signal], count: Int, ready: Channel[String]) -> Void
  ch = System.subscribe(signals).unwrap!
  ready.send(name, 1000).unwrap!
  count.times do |_n|
    puts("#{name} #{ch.recv(60000).unwrap!}")
    IO.flush()
  end

end

def main() -> Void
  ready: Channel[String] = Channel.new(2)
  a = Task.spawn do listen("a", [System.Signal.Term], 1, ready) end
  b = Task.spawn do listen("b", [System.Signal.Term, System.Signal.Usr1, System.Signal.Term], 2, ready) end
  ready.recv(5000).unwrap!
  ready.recv(5000).unwrap!
  puts("ready")
  IO.flush()
  Task.await(a)
  Task.await(b)
end
"""

# A subscription ended by its close or by the cancel of its task, then subscribed again, or not.
ENDS = """\
def subscriber(ready: Channel[String], how: String) -> Void
  ch = System.subscribe([System.Signal.Usr1]).unwrap!
  ready.send("subscribed", 1000).unwrap!
  case how
    "close" -> ch.close
    "cancel" -> Task.sleep(60000)
    _ -> nil
  end

end

def main() -> Void
  how = System.args()[0]
  ready: Channel[String] = Channel.new(1)
  downs: Channel[String] = Channel.new(1)
  t = Task.spawn do subscriber(ready, how) end
  Task.monitor(t, downs) do |down| down.reason.to_s end
  ready.recv(5000).unwrap!
  if how == "cancel"
    Task.cancel(t)
  end

  downs.recv(5000).unwrap!
  if System.args()[1] == "again"
    ch = System.subscribe([System.Signal.Usr1]).unwrap!
    puts("ready")
    IO.flush()
    puts("got #{ch.recv(60000).unwrap!}")
  else
    puts("ready")
    IO.flush()
    Task.sleep(60000)
  end

end
"""

# Rounds of a burst that ends in one Usr1. The program reads nothing of `ch` until `last` says that the Usr1 is queued,
# so the first two values of `ch` are one Term and the Usr1, in any order. A Term that is handled later comes behind.
BURST = """\
def main() -> Void
  ch = System.subscribe([System.Signal.Term, System.Signal.Usr1]).unwrap!
  last = System.subscribe([System.Signal.Usr1]).unwrap!
  puts("ready")
  IO.flush()
  System.args()[0].to_i!.times do |_n|
    last.recv(60000).unwrap!
    got = [ch.recv(60000).unwrap!.to_s, ch.recv(60000).unwrap!.to_s]
    puts(got.sort.join(" "))
    IO.flush()
  end

  gets().unwrap!
end
"""

# What a subscribed program sees of its channel, and what a child it spawns inherits.
API = """\
def main() -> Void
  ch = System.subscribe([System.Signal.Term, System.Signal.Term]).unwrap!
  case ch.send(System.Signal.Term, 0)
    ok(_) -> puts("sent")
    error(e) -> puts("#{e.kind}: #{e.message}")
  end

  puts(ch.address.send(System.Signal.Term, 0).message)
  code = (
    "import signal; print(signal.getsignal(signal.SIGTERM) == signal.SIG_DFL, " +
    "signal.getsignal(signal.SIGUSR1) == signal.SIG_DFL, sorted(signal.pthread_sigmask(signal.SIG_BLOCK, [])))"
  )
  p = Process.spawn_captured(System.args()[0], ["-c", code]).unwrap!
  puts(Process.read_line(p, 10000).unwrap!)
  Process.wait(p, 10000).unwrap!
  ch.close
  puts(ch.recv(0).message)
end
"""

# Many lines through the blocking stdout fallback while the test sends subscribed signals: no write fails.
LINES = """\
def main() -> Void
  _ch = System.subscribe([System.Signal.Usr1]).unwrap!
  line = "x" * 1000
  IO.warn("ready")
  500.times do |n|
    puts("#{n} #{line}")
  end

end
"""

READY_AND_SLEEP = """\
def main() -> Void
  ch = System.subscribe([System.Signal.Term]).unwrap!
  puts("ready")
  IO.flush()
  Task.sleep(60000)
  puts(ch.recv(0).message)
end
"""

# A signal that comes before the subscription, at the start of the VM or a little later, takes the stop path.
LATE = """\
def main() -> Void
  Task.sleep(5000)
  _ch = System.subscribe([System.Signal.Term]).unwrap!
  puts("subscribed")
end
"""

IGNORED = """\
def main() -> Void
  case System.subscribe([System.Signal.Int])
    ok(_) -> puts("subscribed")
    error(e) -> puts("#{e.kind}: #{e.message}")
  end

end
"""


def bytecode(text, tmp_path, name="program"):
    source = tmp_path / (name + ".agc")
    source.write_text(text, encoding="utf-8")
    return compile_agc(source, tmp_path / (name + ".agcb"))


def start(adopt, tmp_path, text, *args, schedulers=1, flags=(), **options):
    return adopt(start_vm(bytecode(text, tmp_path), *args, flags=("--schedulers", str(schedulers), *flags), **options))


@host_only(WINDOWS, POSIX)
@SCHEDULERS
@pytest.mark.parametrize("mode", ["running", "channel", "sleeping", "process", "deadline"])
def test_a_signal_reaches_the_subscriber_however_it_waits(tmp_path, adopt, schedulers, mode):
    vm = start(adopt, tmp_path, WAITS, mode, PYTHON, schedulers=schedulers)
    assert vm.next_line(WAIT_SECONDS) == "ready"
    sent = time.monotonic()
    os.kill(vm.process.pid, signal.SIGTERM)
    assert vm.next_line(WAIT_SECONDS) == "got System.Signal.Term"
    # A subscribed signal never starts the stop path, and one value is queued for it.
    assert vm.next_line(WAIT_SECONDS) == "channel: timed out"
    assert vm.wait(WAIT_SECONDS) == 0
    if mode == "channel":
        assert time.monotonic() - sent < scaled(5), "the signal wakes a scheduler that sleeps in the loop"


@host_only(WINDOWS, POSIX)
@SCHEDULERS
def test_two_tasks_get_each_signal_they_subscribed_to(tmp_path, adopt, schedulers):
    vm = start(adopt, tmp_path, TWO_TASKS, schedulers=schedulers)
    assert vm.next_line(WAIT_SECONDS) == "ready"
    os.kill(vm.process.pid, signal.SIGTERM)
    first = sorted([vm.next_line(WAIT_SECONDS), vm.next_line(WAIT_SECONDS)])
    assert first == ["a System.Signal.Term", "b System.Signal.Term"]
    os.kill(vm.process.pid, signal.SIGUSR1)
    assert vm.next_line(WAIT_SECONDS) == "b System.Signal.Usr1"
    assert vm.wait(WAIT_SECONDS) == 0


@host_only(WINDOWS, POSIX)
@SCHEDULERS
# A return and a crash of the subscribing task end it through the same release as a cancel (agc_close_owned).
@pytest.mark.parametrize("how", ["close", "cancel"])
def test_an_ended_subscription_gives_the_signal_back_to_the_stop_path(tmp_path, adopt, schedulers, how):
    vm = start(adopt, tmp_path, ENDS, how, "once", schedulers=schedulers)
    assert vm.next_line(WAIT_SECONDS) == "ready"
    os.kill(vm.process.pid, signal.SIGUSR1)
    assert vm.wait(WAIT_SECONDS) == -signal.SIGUSR1


@host_only(WINDOWS, POSIX)
@SCHEDULERS
def test_a_signal_can_be_subscribed_to_again_after_its_subscription_ended(tmp_path, adopt, schedulers):
    vm = start(adopt, tmp_path, ENDS, "close", "again", schedulers=schedulers)
    assert vm.next_line(WAIT_SECONDS) == "ready"
    os.kill(vm.process.pid, signal.SIGUSR1)
    assert vm.next_line(WAIT_SECONDS) == "got System.Signal.Usr1"
    assert vm.wait(WAIT_SECONDS) == 0


@host_only(WINDOWS, POSIX)
@SCHEDULERS
# Many short bursts: in each one the Usr1 may come while a Term is handled, and nothing after it makes up for a lost one.
@pytest.mark.parametrize("terms, rounds", [(1000, 1), (3, 500)])
def test_a_burst_queues_one_value_per_signal(tmp_path, adopt, schedulers, terms, rounds):
    vm = start(adopt, tmp_path, BURST, str(rounds), schedulers=schedulers, stdin=True)
    assert vm.next_line(WAIT_SECONDS) == "ready"
    for round_number in range(rounds):
        for _ in range(terms):
            os.kill(vm.process.pid, signal.SIGTERM)
        os.kill(vm.process.pid, signal.SIGUSR1)
        assert vm.next_line(WAIT_SECONDS) == "System.Signal.Term System.Signal.Usr1", round_number


@host_only(WINDOWS, POSIX)
@SCHEDULERS
def test_the_signal_channel_is_read_only_and_a_child_starts_with_default_signals(tmp_path, adopt, schedulers):
    vm = start(adopt, tmp_path, API, PYTHON, schedulers=schedulers)
    assert vm.next_line(WAIT_SECONDS) == "argument: signal: channel is read only"
    assert vm.next_line(WAIT_SECONDS) == "signal: channel is read only"
    assert vm.next_line(WAIT_SECONDS) == "True True []"
    assert vm.next_line(WAIT_SECONDS) == "channel: closed"
    assert vm.wait(WAIT_SECONDS) == 0


@host_only(WINDOWS, POSIX)
def test_a_subscribed_signal_does_not_break_a_blocking_write(tmp_path, adopt):
    vm = adopt(Child([*vm_command(), "--schedulers", "1", "--", bytecode(LINES, tmp_path)], capture_stderr=True,
                     read_stdout=False, env={**os.environ, "AGENTICA_VM_TEST_BLOCKING_OUTPUT": "1"}))
    assert vm.next_stderr_line(WAIT_SECONDS) == "ready"
    # The pipe is full and the VM blocks in write(2): each signal lands in the middle of it.
    time.sleep(0.3)
    for _ in range(20):
        os.kill(vm.process.pid, signal.SIGUSR1)
        time.sleep(0.01)
    lines = vm.process.stdout.read().decode().splitlines()
    assert vm.wait(WAIT_SECONDS) == 0, vm.stderr_text()
    assert [line.split(" ")[0] for line in lines] == [str(n) for n in range(500)]
    assert vm.stderr_text() == "ready\n"


@host_only(WINDOWS, POSIX)
@pytest.mark.parametrize("flags", [(), ("--sandbox",)])
def test_a_signal_at_start_takes_the_stop_path_and_quit_stops_a_subscribed_program(tmp_path, adopt, flags):
    vm = start(adopt, tmp_path, LATE, flags=flags)
    os.kill(vm.process.pid, signal.SIGTERM)
    assert vm.wait(WAIT_SECONDS) == -signal.SIGTERM
    assert (vm.stdout_text(), vm.stderr_text()) == ("", "")
    # Subscribing needs no permission: --sandbox allows it.
    vm = start(adopt, tmp_path, READY_AND_SLEEP, flags=flags)
    assert vm.next_line(WAIT_SECONDS) == "ready"
    os.kill(vm.process.pid, signal.SIGTERM)
    time.sleep(0.3)
    assert vm.process.poll() is None, "the subscription keeps the run going"
    os.kill(vm.process.pid, signal.SIGQUIT)
    assert vm.wait(WAIT_SECONDS) == 128 + signal.SIGQUIT


@host_only(WINDOWS, POSIX)
def test_a_signal_during_the_end_of_the_run_takes_the_stop_path(tmp_path, adopt):
    fifo = tmp_path / "fifo"
    peer = adopt(Child([PYTHON, FIXTURES / "stop-peer.py", "fill", fifo], stdin=True))
    assert peer.next_line(WAIT_SECONDS) == "ready"
    text = """\
def main() -> Void
  _ch = System.subscribe([System.Signal.Term]).unwrap!
  f = File.open(System.args()[0], "write", 5000).unwrap!
  File.write(f, "x", 1000).unwrap!
  puts("ready")
  IO.flush()
end
"""
    vm = start(adopt, tmp_path, text, fifo)
    assert vm.next_line(WAIT_SECONDS) == "ready"
    time.sleep(0.3)
    # main has returned and the flush waits for the full FIFO: the subscription is over, so Terms end the run long
    # before the 30-second flush limit. Term goes in a loop: on a loaded runner the first may still reach the channel.
    deadline = time.monotonic() + min(scaled(5), 25)
    while vm.process.poll() is None and time.monotonic() < deadline:
        os.kill(vm.process.pid, signal.SIGTERM)
        time.sleep(0.3)
    assert vm.wait(1) == -signal.SIGTERM


@host_only(WINDOWS, "a signal inherited as ignored (nohup) has no Windows form")
def test_a_signal_the_vm_started_ignoring_cannot_be_subscribed_to(tmp_path, adopt):
    code = bytecode(IGNORED, tmp_path)
    vm = adopt(Child([PYTHON, FIXTURES / "stop-peer.py", "launch", "ignore", *vm_command(), "--", code]))
    assert vm.next_line(WAIT_SECONDS) == "system.signal: signal: ignored when the program started"
    assert vm.wait(WAIT_SECONDS) == 0


IGNORED_AND_USR1 = """\
def main() -> Void
  signals = System.subscribe([System.Signal.Int, System.Signal.Usr1]).unwrap!
  puts("subscribed")
  IO.flush()
  puts(signals.recv(30000).unwrap!.to_s)
end
"""


@host_only(WINDOWS, "a signal inherited as ignored (nohup) has no Windows form")
def test_a_signal_ignored_at_start_stays_ignored_and_the_others_are_subscribed(tmp_path, adopt):
    code = bytecode(IGNORED_AND_USR1, tmp_path)
    vm = adopt(Child([PYTHON, FIXTURES / "stop-peer.py", "launch", "ignore", *vm_command(), "--", code]))
    assert vm.next_line(WAIT_SECONDS) == "subscribed"
    os.kill(vm.process.pid, signal.SIGINT)
    os.kill(vm.process.pid, signal.SIGUSR1)
    assert vm.next_line(WAIT_SECONDS) == "System.Signal.Usr1"
    assert vm.wait(WAIT_SECONDS) == 0


def test_subscribe_answers_on_every_system(tmp_path, adopt):
    """The one case that runs everywhere: Windows has no subscription, and says so with a system.signal error."""
    vm = start(adopt, tmp_path, IGNORED.replace("System.Signal.Int", "System.Signal.Term"))
    want = "system.signal: signal: not supported on this system" if WINDOWS else "subscribed"
    assert vm.next_line(WAIT_SECONDS) == want
    assert vm.wait(WAIT_SECONDS) == 0


# A Process.spawn_group child that starts a grandchild and prints its pid on the program's stdout, which it inherits.
# After "go" on stdin the program signals the group (term), closes the child (close) or ends with the child running
# (end).
ENTRYPOINT = """\
def main() -> Void
  args = System.args()
  child = Process.spawn_group(args[1], ["-c", args[2]]).unwrap!
  gets().unwrap!
  case args[0]
    "term" ->
      Process.signal_group(child, System.Signal.Term).unwrap!
      puts("exit #{Process.wait(child, 10000).unwrap!}")
      puts(Process.signal_group(child, System.Signal.Term).message)
    "close" ->
      Process.close(child)
      puts("closed")
    _ -> puts(Process.read_line(child, 1000).message)
  end

end
"""

GRANDCHILD = "import subprocess, sys, time; g = subprocess.Popen(['sleep', '60']); print(g.pid, flush=True); " \
             "time.sleep(60)"


def zombie(pid):
    """True when Linux shows PID as a zombie that its new parent has not reaped yet (macOS has no /proc)."""
    try:
        with open("/proc/%d/stat" % pid, encoding="utf-8") as stat:
            return stat.read().rsplit(")", 1)[1].split()[0] == "Z"
    except FileNotFoundError:
        return False
    except ProcessLookupError:
        return True


def gone(pid):
    """True once PID has exited."""
    deadline = time.monotonic() + WAIT_SECONDS
    while time.monotonic() < deadline:
        try:
            os.kill(pid, 0)
        except ProcessLookupError:
            return True
        if zombie(pid):
            return True
        time.sleep(0.05)
    return False


@host_only(WINDOWS, "process groups and POSIX signals; spawn_group returns a system.signal error on Windows")
@SCHEDULERS
@pytest.mark.parametrize("how", ["term", "close", "end"])
def test_a_group_child_shares_stdout_and_its_whole_group_stops(tmp_path, adopt, schedulers, how):
    vm = start(adopt, tmp_path, ENTRYPOINT, how, PYTHON, GRANDCHILD, schedulers=schedulers, stdin=True)
    grandchild = int(vm.next_line(WAIT_SECONDS))
    vm.process.stdin.write(b"go\n")
    vm.process.stdin.flush()
    if how == "term":
        assert vm.next_line(WAIT_SECONDS) == "exit 143"
        assert vm.next_line(WAIT_SECONDS) == "process: the child has exited"
    elif how == "close":
        assert vm.next_line(WAIT_SECONDS) == "closed"
    else:
        assert vm.next_line(WAIT_SECONDS) == "process: the child uses the program's stdin, stdout and stderr"
    assert vm.wait(WAIT_SECONDS) == 0
    assert gone(grandchild)


# Process.signal on a plain child, the errors of a closed, exited or groupless child, and System.signal on a process
# that is not a child (args: its pid). A wrong name leaves the process alone.
SEND = """\
def main() -> Void
  child = Process.spawn("sleep", ["60"]).unwrap!
  puts(Process.signal_group(child, System.Signal.Term).message)
  Process.signal(child, System.Signal.Kill).unwrap!
  puts("exit #{Process.wait(child, 10000).unwrap!}")
  captured = Process.spawn_captured("sleep", ["60"]).unwrap!
  Process.signal(captured, System.Signal.Term).unwrap!
  puts("output #{Process.output(captured, 10000).unwrap!.status}")
  puts(Process.signal(child, System.Signal.Term).message)
  Process.close(child)
  puts(Process.signal(child, System.Signal.Term).message)
  pid = System.args()[0].to_i!
  puts(System.signal(pid, System.Signal.Term, "slee").message)
  IO.flush()
  gets().unwrap!
  case System.signal(pid, System.Signal.Term, "sleep")
    ok(_) -> puts("sent")
    error(e) -> puts("#{e.kind}: #{e.message}")
  end

end
"""


@host_only(WINDOWS, "Process.signal and System.signal need POSIX signals; Windows returns system.signal errors")
@SCHEDULERS
def test_a_signal_reaches_a_child_or_a_named_process(tmp_path, adopt, schedulers):
    other = subprocess.Popen(["sleep", "60"])
    try:
        vm = start(adopt, tmp_path, SEND, str(other.pid), schedulers=schedulers, stdin=True)
        assert vm.next_line(WAIT_SECONDS) == "process: the child does not lead a process group"
        assert vm.next_line(WAIT_SECONDS) == "exit 137"
        assert vm.next_line(WAIT_SECONDS) == "output some(143)"
        assert vm.next_line(WAIT_SECONDS) == "process: the child has exited"
        assert vm.next_line(WAIT_SECONDS) == "process: process is closed"
        if TARGET_OS != "linux":
            assert vm.next_line(WAIT_SECONDS) == "signal: pidfd is unavailable"
            vm.process.stdin.write(b"go\n")
            vm.process.stdin.flush()
            assert vm.next_line(WAIT_SECONDS) == "system.signal: signal: pidfd is unavailable"
            assert vm.wait(WAIT_SECONDS) == 0
            return
        assert vm.next_line(WAIT_SECONDS) == "signal: the process has another name"
        time.sleep(0.2)
        assert other.poll() is None
        vm.process.stdin.write(b"go\n")
        vm.process.stdin.flush()
        assert vm.next_line(WAIT_SECONDS) == "sent"
        assert vm.wait(WAIT_SECONDS) == 0
        assert other.wait(WAIT_SECONDS) == -signal.SIGTERM
    finally:
        other.kill()
        other.wait()


DENIED = """\
def main() -> Void
  puts(Process.spawn_group("sleep", ["60"]).message)
  puts(System.signal(1, System.Signal.Term, "init").message)
end
"""


def test_deny_run_turns_off_spawn_group_and_system_signal(tmp_path, adopt):
    vm = start(adopt, tmp_path, DENIED, flags=("--deny-run",))
    assert vm.next_line(WAIT_SECONDS) == "denied: --deny-run turns off starting programs"
    assert vm.next_line(WAIT_SECONDS) == "denied: --deny-run turns off signalling processes"
    assert vm.wait(WAIT_SECONDS) == 0


# Closes a socket with megabytes in its write buffer (TCP.write), then sleeps or, with "end", ends.
WRITE_CLOSE_SLEEP = """\
def main() -> Void
  listener = TCP.listen("127.0.0.1", 0).unwrap!
  puts(TCP.local_port(listener))
  IO.flush()
  socket = TCP.accept(listener, 5000).unwrap!
  TCP.write_limit(socket, 16777216).unwrap!
  chunk = "x" * 65536
  i = 0
  while i < 200
    TCP.write(socket, chunk, 5000).unwrap!
    i += 1
  end

  TCP.close(socket)
  puts("written")
  IO.flush()
  if System.args()[0] == "sleep"
    Task.sleep(60000)
  end
end
"""


@host_only(WINDOWS, "Windows has no POSIX signals")
@SCHEDULERS
@pytest.mark.parametrize("mode", ["sleep", "end"])
def test_a_stop_signal_does_not_wait_for_the_peer_of_a_closed_socket(tmp_path, adopt, schedulers, mode):
    """The socket is closed with megabytes in its write buffer, and the peer never reads. A SIGTERM then ends the run
    without the 30 seconds of the flush limit, and the warning says that bytes were dropped: while the program still
    runs (`sleep`), and when main has ended and the run already waits for the socket (`end`, #1652)."""
    vm = adopt(start_vm(compile_text(WRITE_CLOSE_SLEEP, "write_stop", tmp_path), mode,
                        env={"AGENTICA_SCHEDULERS": str(schedulers)}))
    port = int(vm.next_line())
    with socket.create_connection(("127.0.0.1", port), timeout=scaled(30)):
        assert vm.next_line() == "written"
        if mode == "end":
            time.sleep(0.5)
        started = time.monotonic()
        os.kill(vm.process.pid, signal.SIGTERM)
        vm.wait()
        assert time.monotonic() - started < scaled(10)
    assert "warning: closed sockets dropped" in vm.stderr_text()


@host_only(WINDOWS, "Windows has no POSIX signals")
@SCHEDULERS
def test_the_warning_after_a_stop_signal_reaches_a_file_when_the_program_runs_from_source(tmp_path, adopt, schedulers):
    """Standard error is a regular file, so a pool thread writes the warning, and the front end ran in this process
    (`--no-cache`): the exit waits for that write (#1656). Without the wait the write loses the race in most runs
    under the C locale and in none under C.UTF-8 (measured, not explained), so the locale is C and the round is
    repeated three times."""
    source = tmp_path / "write_stop.agc"
    source.write_text(WRITE_CLOSE_SLEEP, encoding="utf-8")
    for round_number in range(3):
        errors = tmp_path / ("errors%d.txt" % round_number)
        with open(errors, "wb") as stderr:
            vm = adopt(Child([vm_binary(), "--no-cache", "--schedulers", str(schedulers), source, "sleep"],
                             env=vm_environment({"LC_ALL": "C", "LANG": "C"}), stderr=stderr))
            port = int(vm.next_line())
            with socket.create_connection(("127.0.0.1", port), timeout=scaled(30)):
                assert vm.next_line() == "written"
                started = time.monotonic()
                os.kill(vm.process.pid, signal.SIGTERM)
                vm.wait()
                assert time.monotonic() - started < scaled(10)
        assert "warning: closed sockets dropped" in errors.read_text(encoding="utf-8"), round_number
