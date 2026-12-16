"""The TCP builtins of the VM against Node peers.

fixtures/tcp-peer.js is the independent peer: `servers` listens on several
ports (fragments, resets, silence, ...) and prints their numbers as JSON;
`clients` connects to a VM server. Everything is on 127.0.0.1 or localhost
with port 0.
"""
import errno
import json
import os
import re
import socket
import ssl
import struct
import subprocess
import sys
import threading
import time

import pytest

from tests.agentica_test import (FIXTURES, SLOW, TARGET_OS, TEST_SCHEDULERS, WAIT_SECONDS, Child, compile_text, require,
                                 run, run_vm, scaled, start_vm, vm_command, vm_environment, SKIP_HARNESS, skip)

try:
    from hypothesis import given, settings, strategies as st
except ImportError:  # the property test skips locally without Hypothesis and fails in CI (require)
    given = settings = st = None

PEER = FIXTURES / "tcp-peer.js"


def ipv6_localhost():
    """True when ::1 accepts connections here, like the original test's probe."""
    try:
        with socket.socket(socket.AF_INET6) as listener:
            listener.bind(("::1", 0))
            listener.listen(1)
            socket.create_connection(("::1", listener.getsockname()[1]), timeout=scaled(5)).close()
        return True
    except OSError:
        return False


def require_ipv6():
    """Skips without IPv6 localhost, but fails in CI, where every runner has it (as for a missing tool)."""
    if ipv6_localhost():
        return
    if os.environ.get("CI"):
        pytest.fail("no IPv6 localhost on this CI runner")
    skip(SKIP_HARNESS, "no IPv6 localhost")


CLIENT_PROGRAM = """\
def main() -> Void
  echo = Result.unwrap!(TCP.connect("localhost", %d, 5000))
  Result.unwrap!(TCP.send_bytes(echo, Bytes.from_list([195]).unwrap!, 5000))
  Result.unwrap!(TCP.send_bytes(echo, Bytes.from_list([177, 10]).unwrap!, 5000))
  puts(Result.unwrap!(TCP.read_line(echo, 5000)))
  TCP.close(echo)
  pieces = Result.unwrap!(TCP.connect("127.0.0.1", %d, 5000))
  puts(Result.unwrap!(TCP.read_line(pieces, 5000)))
  IO.inspect(TCP.read_line(pieces, 5000))
  IO.inspect(TCP.read_line(pieces, 5000))
  IO.inspect(TCP.recv_bytes(pieces, 4, 5000))
  TCP.close(pieces)
  reset = Result.unwrap!(TCP.connect("127.0.0.1", %d, 5000))
  Result.unwrap!(TCP.send(reset, "x", 5000))
  IO.inspect(TCP.read_line(reset, 5000))
  TCP.close(reset)
  long = Result.unwrap!(TCP.connect("127.0.0.1", %d, 5000))
  IO.inspect(TCP.read_line(long, 5000))
  IO.inspect(TCP.read_line(long, 5000))
  silent = Result.unwrap!(TCP.connect("127.0.0.1", %d, 5000))
  IO.inspect(TCP.read_line(silent, 100))
  IO.inspect(TCP.send(silent, "x", 1000))
  stuck = Result.unwrap!(TCP.connect("127.0.0.1", %d, 5000))
  big = "abcdefgh"
  round = 0
  while round < 22
    big = big + big
    round = round + 1
  end
  sent = TCP.send(stuck, big, 200)
  rounds = 1
  while Result.ok?(sent) && rounds < 16
    sent = TCP.send(stuck, big, 200)
    rounds = rounds + 1
  end
  IO.inspect(sent)
  IO.inspect(TCP.send(stuck, "x", 1000))
  partial = Result.unwrap!(TCP.connect("127.0.0.1", %d, 5000))
  IO.inspect(TCP.read_line(partial, 5000))
  refused = TCP.connect("127.0.0.1", %d, 5000)
  puts(Result.message(refused))
end
"""

SERVER_PROGRAM = """\
def serve(socket: TCP.Socket) -> Void
  line = TCP.read_line(socket, 10000)
  while Result.ok?(line)
    Result.unwrap!(TCP.send(socket, "hello #{Result.unwrap!(line)}\\n", 10000))
    line = TCP.read_line(socket, 10000)
  end
  TCP.close(socket)
end

def main() -> Void
  listener = Result.unwrap!(TCP.listen("127.0.0.1", 0))
  puts(TCP.local_port(listener))
  IO.flush()
  a = Task.spawn_owning(&serve, Result.unwrap!(TCP.accept(listener, 10000)))
  b = Task.spawn_owning(&serve, Result.unwrap!(TCP.accept(listener, 10000)))
  Task.await(a)
  Task.await(b)
  TCP.close_listener(listener)
  puts("served")
end
"""

OWNERS_PROGRAM = """\
def boom(socket: TCP.Socket) -> Result[Int]
  zero = 0
  return ok(1 / zero)
end

def dial(port: Int) -> Void
  Result.unwrap!(TCP.connect("127.0.0.1", port, 5000))
end

def main() -> Void
  crashed = Task.spawn_owning(&boom, Result.unwrap!(TCP.connect("127.0.0.1", %d, 5000)))
  puts(Task.await(crashed).ok?)
  Task.await(Task.spawn(&dial, %d))
  puts("ready")
  IO.flush()
  _ = IO.gets()
end
"""

LOCALHOST_PROGRAM = """\
def main() -> Void
  listener = Result.unwrap!(TCP.listen("localhost", 0))
  puts(TCP.local_port(listener))
  IO.flush()
  line = ""
  while line != "end"
    socket = Result.unwrap!(TCP.accept(listener, 10000))
    line = Result.unwrap!(TCP.read_line(socket, 10000))
    peer = TCP.remote_address(socket)
    TCP.close(socket)
    puts("#{line} #{peer} [#{TCP.remote_address(socket)}]")
    IO.flush()
  end
  TCP.close_listener(listener)
end
"""

TAKEN_PROGRAM = """\
def main() -> Void
  listener = TCP.listen("localhost", %d)
  if Result.ok?(listener)
    puts("listening")
  else
    puts(Result.message(listener))
  end
end
"""

WRITERS_PROGRAM = """\
struct Job
  socket: TCP.Socket
  text: String
end

def write(job: Job) -> Result[Void]
  return TCP.send(job.socket, job.text, 30000)
end

def fill(letter: String) -> String
  text = "#{letter}#{letter}#{letter}#{letter}#{letter}#{letter}#{letter}#{letter}"
  round = 0
  while round < 21
    text = text + text
    round = round + 1
  end
  return text
end

def main() -> Void
  socket = Result.unwrap!(TCP.connect("127.0.0.1", %d, 5000))
  a = Task.spawn(&write, Job(socket: socket, text: fill("a")))
  b = Task.spawn(&write, Job(socket: socket, text: fill("b")))
  c = Task.spawn(&write, Job(socket: socket, text: fill("c")))
  IO.inspect(Task.await(a))
  IO.inspect(Task.await(b))
  IO.inspect(Task.await(c))
  TCP.close(socket)
end
"""

EXIT_PROGRAM = """\
def hold(socket: TCP.Socket) -> Result[String]
  return TCP.read_line(socket, 60000)
end

def flood(socket: TCP.Socket) -> Void
  chunk = List.repeat("abcdefgh", 131072).join("")
  while Result.ok?(TCP.send(socket, chunk, 60000))
  end
end

def wait_accept(listener: TCP.Listener) -> Bool
  return Result.ok?(TCP.accept(listener, 60000))
end

def main() -> Void
  watch = Result.unwrap!(TCP.connect("127.0.0.1", %d, 5000))
  Task.spawn(&hold, Result.unwrap!(TCP.connect("127.0.0.1", %d, 5000)))
  Task.spawn(&flood, Result.unwrap!(TCP.connect("127.0.0.1", %d, 5000)))
  Task.spawn(&wait_accept, Result.unwrap!(TCP.listen("127.0.0.1", 0)))
  Task.sleep(200)
  IO.inspect(watch)
  puts("done")
end
"""



# The UCRT's errno values for libuv's socket errors on Windows (vm/net_windows.c); elsewhere the host's errno.
WINDOWS_ERRNO = {"ECONNREFUSED": 107, "ECONNRESET": 108, "EPIPE": 32}


def errno_number(name):
    """The errno number the VM shows for an errno name on the target system."""
    return WINDOWS_ERRNO[name] if TARGET_OS == "windows" else getattr(errno, name)


def system_error(name):
    """The `system error:` text of the VM for an errno name: the host's number and its strerror text."""
    code = errno_number(name)
    return "system error: %s; errno=%d" % (os.strerror(code), code)


REFUSED_HEAD = "network: connection failed\n  host: 127.0.0.1\n  port: %d\n"
RESET = 'error("could not read from the stream\\n  %s", kind: "net.closed", code: %d)\n' % (
    system_error("ECONNRESET"), errno_number("ECONNRESET"))

def start_peer(adopt, node):
    """The Node servers: returns (peer, ports); the peer prints events such as `closed watch`."""
    peer = adopt(Child([node, PEER, "servers"]))
    return peer, json.loads(peer.next_line())


def run_text(tmp_path, name, text, env=None):
    return run_vm(compile_text(text, name, tmp_path), env=vm_environment(env))


def trace_env(tmp_path):
    trace = tmp_path / "vm.trace"
    return trace, {"AGENTICA_VM_TRACE": "io", "AGENTICA_VM_TRACE_FILE": str(trace)}


def test_client_reads_fragments_eof_resets_long_lines_and_timeouts_from_node_peers(tmp_path, adopt, node):
    _, ports = start_peer(adopt, node)
    # A port freed before the client dials it can be taken by another listener on the host, and a bound socket that
    # never listened does not refuse on macOS (XNU drops the SYN). So the port stays held by an established
    # connection whose listener is closed: no listener answers the SYN, so every kernel refuses it.
    # No SO_REUSEADDR (which create_server sets), so no other socket can bind the port while the connection holds it.
    with socket.socket(socket.AF_INET) as listener:
        listener.bind(("127.0.0.1", 0))
        listener.listen(1)
        with socket.create_connection(listener.getsockname(), timeout=scaled(10)) as holder:
            held, _ = listener.accept()
            with held:
                listener.close()
                ports["refused"] = holder.getpeername()[1]
                args = tuple(ports[name] for name in ("echo", "fragments", "reset", "long", "silent", "silent",
                                                      "partial", "refused"))
                result = run_text(tmp_path, "client", CLIENT_PROGRAM % args)
    assert result.code == 0, result.stderr
    assert result.stdout == ("ñ\n"
                             "ñ😀\n"
                             'ok("tail")\n'
                             'error("network: end of input", kind: "net.eof")\n'
                             "ok(<Bytes 0>)\n"
                             + RESET +
                             'error("network: line exceeds 1048576 bytes", kind: "net.too_large")\n'
                             'error("network: socket is closed", kind: "net.closed")\n'
                             'error("network: operation timed out", kind: "net.timeout")\n'
                             'error("network: socket is closed", kind: "net.closed")\n'
                             'error("network: operation timed out", kind: "net.timeout")\n'
                             'error("network: socket is closed", kind: "net.closed")\n'
                             + RESET +
                             (REFUSED_HEAD % ports["refused"]) + "  %s\n" % system_error("ECONNREFUSED"))


def test_server_serves_two_node_clients_at_once_one_task_per_connection(tmp_path, adopt, node):
    vm = adopt(start_vm(compile_text(SERVER_PROGRAM, "server", tmp_path)))
    port = vm.next_line()
    clients = run([node, PEER, "clients", port], timeout=WAIT_SECONDS)
    assert clients.code == 0, clients.stderr
    assert clients.stdout == "clients ok\n"
    assert vm.next_line() == "served"
    assert vm.wait() == 0, vm.stderr_text()


def test_task_closes_the_connections_it_owns_when_it_crashes_or_returns(tmp_path, adopt, node):
    """The Node peer sees both close."""
    peer, ports = start_peer(adopt, node)
    vm = adopt(start_vm(compile_text(OWNERS_PROGRAM % (ports["watch"], ports["watch"]), "owners", tmp_path),
                        stdin=True))
    assert vm.next_line() == "false"
    assert vm.next_line() == "ready"
    assert peer.next_line() == "closed watch"
    assert peer.next_line() == "closed watch"
    vm.close_stdin()
    assert vm.wait() == 0, vm.stderr_text()


def test_listener_on_localhost_takes_ipv4_and_ipv6_clients_and_knows_their_address(tmp_path, adopt):
    ipv6 = ipv6_localhost()
    vm = adopt(start_vm(compile_text(LOCALHOST_PROGRAM, "localhost", tmp_path)))
    port = int(vm.next_line())

    def send_line(host, text):
        with socket.create_connection((host, port), timeout=scaled(10)) as connection:
            connection.sendall((text + "\n").encode())

    send_line("127.0.0.1", "v4")
    assert vm.next_line() == "v4 127.0.0.1 []"
    if ipv6:
        send_line("::1", "v6")
        assert vm.next_line() == "v6 ::1 []"
    send_line("127.0.0.1", "end")
    assert vm.next_line() == "end 127.0.0.1 []"
    assert vm.wait() == 0, vm.stderr_text()


BYTES_PROGRAM = """\
def main() -> Void
  listener = Result.unwrap!(TCP.listen("127.0.0.1", 0))
  puts(TCP.local_port(listener))
  IO.flush()
  socket = Result.unwrap!(TCP.accept(listener, 10000))
  every = Result.unwrap!(Bytes.from_list((0..255).to_a))
  got = "".bytes
  while got.size < 512
    piece = Result.unwrap!(TCP.recv_bytes(socket, 100, 10000))
    Result.unwrap!(TCP.send_bytes(socket, piece, 10000))
    got = got + piece
  end
  puts(got == every + every)
  puts(OpenSSL.Digest.hexencode(got))
  IO.inspect(TCP.recv_bytes(socket, 1, 10000))
  TCP.close(socket)
  TCP.close_listener(listener)
end
"""


def test_bytes_round_trip_every_byte_value_with_a_python_socket_peer(tmp_path, adopt):
    vm = adopt(start_vm(compile_text(BYTES_PROGRAM, "bytes", tmp_path)))
    port = int(vm.next_line())
    sent = bytes(range(256)) * 2
    with socket.create_connection(("127.0.0.1", port), timeout=scaled(10)) as connection:
        for start, end in ((0, 1), (1, 255), (255, 300), (300, 512)):
            connection.sendall(sent[start:end])
            time.sleep(0.01)
        echoed = b""
        while len(echoed) < len(sent):
            piece = connection.recv(4096)
            assert piece, "the VM closed before echoing every byte"
            echoed += piece
        connection.shutdown(socket.SHUT_WR)
        assert vm.next_line() == "true"
        assert vm.next_line() == sent.hex()
        assert vm.next_line() == "ok(<Bytes 0>)"
    assert echoed == sent
    assert vm.wait() == 0, vm.stderr_text()


def test_listen_on_localhost_fails_when_another_program_holds_the_port_on_ipv6(tmp_path):
    require_ipv6()
    # No SO_REUSEADDR, like the original holder: the VM must find the port taken.
    with socket.socket(socket.AF_INET6) as holder:
        holder.bind(("::1", 0))
        holder.listen(4)
        result = run_text(tmp_path, "taken", TAKEN_PROGRAM % holder.getsockname()[1])
    assert result.code == 0, result.stderr
    assert result.stdout.startswith("network: listen failed\n  host: localhost\n"), result.stdout


def test_two_tasks_writing_to_one_socket_take_the_writer_lock_in_fifo_order(tmp_path, adopt, node):
    peer, ports = start_peer(adopt, node)
    trace, env = trace_env(tmp_path)
    result = run_text(tmp_path, "writers", WRITERS_PROGRAM % ports["collect"], env)
    assert (result.code, result.stdout) == (0, "ok()\nok()\nok()\n"), result.stderr
    size = 8 * 2 ** 21
    assert peer.next_line() == "collect a=%d b=%d c=%d" % (size, size, size)
    # On several schedulers a writer can finish before the next one starts, so none has to wait; Windows takes a
    # 16 MiB send into its buffers at once, so there too no writer waits.
    if not TEST_SCHEDULERS and TARGET_OS != "windows":
        assert " io lock_wait " in trace.read_text(), "a writer waited for the lock"


RESET_SEND_PROGRAM = """\
def main() -> Void
  listener = TCP.listen("127.0.0.1", 0).unwrap!
  puts(TCP.local_port(listener))
  IO.flush()
  socket = TCP.accept(listener, 5000).unwrap!
  puts("accepted")
  IO.flush()
  _ = IO.gets()
  sent = TCP.send(socket, "x", 5000)
  tries = 1
  while sent.ok? && tries < 100
    Task.sleep(10)
    sent = TCP.send(socket, "x", 5000)
    tries = tries + 1
  end

  IO.inspect(sent)
  TCP.close(socket)
  TCP.close_listener(listener)
  puts("alive")
end
"""


def test_a_direct_send_to_a_peer_that_reset_fails_with_a_write_error_and_the_program_goes_on(tmp_path, adopt):
    """On four schedulers a send on a plain socket calls send() on the scheduler (the direct send, #1188). The Python
    peer closes with SO_LINGER 0, so its kernel answers with RST; the send then fails with `could not write to the
    stream` and ECONNRESET or EPIPE (a send may still go out if the RST has not arrived, so the program retries), and
    the program goes on to its end."""
    vm = adopt(start_vm(compile_text(RESET_SEND_PROGRAM, "reset_send", tmp_path), stdin=True,
                        env={"AGENTICA_SCHEDULERS": "4"}))
    port = int(vm.next_line())
    with socket.create_connection(("127.0.0.1", port), timeout=scaled(10)) as peer:
        assert vm.next_line() == "accepted"
        linger = struct.pack("HH" if sys.platform == "win32" else "ii", 1, 0)
        peer.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, linger)
    go(vm)
    failed = vm.next_line()
    assert failed.startswith('error("could not write to the stream\\n'), failed
    code = re.search(r"errno=(\d+)", failed)
    assert code and int(code.group(1)) in {errno_number("ECONNRESET"), errno_number("EPIPE")}, failed
    assert vm.next_line() == "alive"
    vm.close_stdin()
    assert vm.wait() == 0, vm.stderr_text()


# The listener of the write programs: plain, or TLS when a directory of certificates is the last argument.
WRITE_LISTEN = """\
def open_listener() -> TCP.Listener
  args = System.args()
  if args.length < 2
    return TCP.listen("127.0.0.1", 0).unwrap!
  end

  dir = args[1]
  context = TLS.server_context(TLS.ServerOptions(cert_file: "#{dir}/server.pem", key_file: "#{dir}/server-key.pem"))
  TLS.listen("127.0.0.1", 0, context.unwrap!).unwrap!
end

"""

WRITE_PROGRAM = WRITE_LISTEN + """\
def main() -> Void
  listener = open_listener()
  puts(TCP.local_port(listener))
  IO.flush()
  socket = TCP.accept(listener, 5000).unwrap!
  puts(TCP.write_limit(socket, 1023).ok?)
  TCP.write_limit(socket, 16777216).unwrap!
  pad = "x" * 4088
  i = 0
  while i < 3000
    TCP.write(socket, "#{1000000 + i}#{pad}\\n", 5000).unwrap!
    i += 1
  end

  puts("written")
  IO.flush()
  TCP.flush(socket, 30000).unwrap!
  puts("flushed")
  TCP.close(socket)
  puts(TCP.write(socket, "late", 5000).ok?)
  TCP.close_listener(listener)
end
"""


def write_args(secure):
    return ("x", str(FIXTURES / "tls")) if secure else ("x",)


def write_peer(port, secure):
    """A connection to the write program: plain, or TLS checked against the fixtures' CA."""
    peer = socket.create_connection(("127.0.0.1", port), timeout=scaled(30))
    if not secure:
        return peer
    context = ssl.create_default_context(cafile=str(FIXTURES / "tls" / "ca.pem"))
    return context.wrap_socket(peer, server_hostname="localhost")


REMOTE_PORT_PROGRAM = WRITE_LISTEN + """\
def main() -> Void
  listener = open_listener()
  puts(TCP.local_port(listener))
  IO.flush()
  socket = TCP.accept(listener, 5000).unwrap!
  puts(TCP.remote_port(socket))
  IO.flush()
  back = TCP.connect("127.0.0.1", IO.gets().unwrap!.to_i!, 5000).unwrap!
  puts(TCP.remote_port(back))
  TCP.close(back)
  TCP.close(socket)
  puts("#{TCP.remote_port(socket)} #{TCP.remote_port(back)}")
  TCP.close_listener(listener)
end
"""


@pytest.mark.parametrize("secure", [False, True], ids=["tcp", "tls"])
def test_remote_port_is_the_peers_port_on_both_sides_and_zero_after_the_close(tmp_path, adopt, secure):
    vm = adopt(start_vm(compile_text(REMOTE_PORT_PROGRAM, "remote_port", tmp_path), *write_args(secure), stdin=True))
    port = int(vm.next_line())
    with write_peer(port, secure) as peer, socket.create_server(("127.0.0.1", 0)) as server:
        assert int(vm.next_line()) == peer.getsockname()[1]
        vm.process.stdin.write(b"%d\n" % server.getsockname()[1])
        vm.process.stdin.flush()
        accepted, _ = server.accept()
        accepted.close()
        assert int(vm.next_line()) == server.getsockname()[1]
        assert vm.next_line() == "0 0"
    assert vm.wait() == 0, vm.stderr_text()


@pytest.mark.parametrize("secure", [False, True], ids=["tcp", "tls"])
@pytest.mark.parametrize("schedulers", ["1", "4"])
def test_writes_return_while_the_peer_does_not_read_and_a_flush_waits_for_every_byte(tmp_path, adopt, schedulers,
                                                                                       secure):
    """3000 writes of 4 KiB (12 MiB, under the 16 MiB limit set with TCP.write_limit) all return while the Python peer
    reads nothing, where a send would wait for the peer; on a TLS socket the buffer holds the records. The peer then
    reads: the flush ends, and every line arrived once and in order. A limit out of range and a write after the close
    are errors."""
    vm = adopt(start_vm(compile_text(WRITE_PROGRAM, "write", tmp_path), *write_args(secure),
                        env={"AGENTICA_SCHEDULERS": schedulers}))
    port = int(vm.next_line())
    with write_peer(port, secure) as peer:
        assert vm.next_line() == "false"
        assert vm.next_line() == "written"
        lines = peer.makefile("rb").read().split(b"\n")
    assert lines.pop() == b""
    assert [line[:7] for line in lines] == [b"%d" % (1000000 + i) for i in range(3000)]
    assert all(line[7:] == b"x" * 4088 for line in lines)
    assert [vm.next_line(), vm.next_line()] == ["flushed", "false"]
    assert vm.wait() == 0, vm.stderr_text()


WRITE_CLOSE_PROGRAM = WRITE_LISTEN + """\
def main() -> Void
  listener = open_listener()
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

  if System.args()[0] == "close"
    TCP.close(socket)
  end

  puts("written")
end
"""


# Each pair of a transport, an ending and a scheduler count comes up once.
@pytest.mark.parametrize("secure, ending, schedulers", [
    (False, "close", "1"), (False, "end", "4"), (True, "close", "4"), (True, "end", "1"),
], ids=["tcp-close-1", "tcp-end-4", "tls-close-4", "tls-end-1"])
def test_a_close_and_the_end_of_the_run_send_the_written_bytes_to_a_late_reader(tmp_path, adopt, schedulers, ending,
                                                                                 secure):
    """200 writes of 64 KiB all return, then the program closes the socket, or just ends, without a flush. The Python
    peer starts to read half a second later and still gets every byte before the end of the stream, which on a TLS
    socket is close_notify after the last record."""
    vm = adopt(start_vm(compile_text(WRITE_CLOSE_PROGRAM, "write_close", tmp_path), ending,
                        *write_args(secure)[1:], env={"AGENTICA_SCHEDULERS": schedulers}))
    port = int(vm.next_line())
    with write_peer(port, secure) as peer:
        assert vm.next_line() == "written"
        time.sleep(0.5)
        got = peer.makefile("rb").read()
    assert (len(got), got.count(b"x")) == (200 * 65536, 200 * 65536)
    assert vm.wait() == 0, vm.stderr_text()
    assert vm.stderr_text() == ""


TLS_MIXED_PROGRAM = WRITE_LISTEN + """\
def main() -> Void
  listener = open_listener()
  puts(TCP.local_port(listener))
  IO.flush()
  socket = TCP.accept(listener, 5000).unwrap!
  TCP.write_limit(socket, 16777216).unwrap!
  a = "a" * 65535 + "\\n"
  i = 0
  while i < 40
    TCP.write(socket, a, 30000).unwrap!
    i += 1
  end

  TCP.send(socket, "b" * 99999 + "\\n", 30000).unwrap!
  i = 0
  while i < 10
    TCP.write(socket, "c\\n", 30000).unwrap!
    i += 1
  end

  TCP.flush(socket, 30000).unwrap!
  TCP.close(socket)
  puts("done")
end
"""


def test_tls_writes_a_long_send_and_more_writes_reach_a_slow_peer_in_order(tmp_path, adopt):
    """On a TLS socket at four schedulers, 40 buffered writes of 64 KiB, a send of 100 KB (over the 64 KiB that a
    scheduler encrypts, so the I/O thread encrypts it behind the buffer) and 10 more writes reach a peer with a 4 KiB
    receive window that starts to read a second late: 51 lines, whole and in order, then close_notify."""
    vm = adopt(start_vm(compile_text(TLS_MIXED_PROGRAM, "tls_mixed", tmp_path), "x", str(FIXTURES / "tls"),
                        env={"AGENTICA_SCHEDULERS": "4"}))
    port = int(vm.next_line())
    raw = socket.socket()
    raw.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4096)
    raw.settimeout(scaled(30))
    raw.connect(("127.0.0.1", port))
    context = ssl.create_default_context(cafile=str(FIXTURES / "tls" / "ca.pem"))
    with context.wrap_socket(raw, server_hostname="localhost") as peer:
        time.sleep(1)
        lines = peer.makefile("rb").read().split(b"\n")
    assert lines.pop() == b""
    assert [line[:1] for line in lines] == [b"a"] * 40 + [b"b"] + [b"c"] * 10
    assert [len(line) for line in lines] == [65535] * 40 + [99999] + [1] * 10
    assert vm.next_line() == "done"
    assert vm.wait() == 0, vm.stderr_text()


def test_a_close_gives_up_at_the_flush_limit_and_the_run_says_what_it_dropped(tmp_path, adopt):
    """The peer never reads, so the bytes of the write buffer cannot go out: with a flush limit of 300 ms the run
    still ends, and a warning on standard error at its end says that bytes were dropped."""
    vm = adopt(start_vm(compile_text(WRITE_CLOSE_PROGRAM, "write_drop", tmp_path), "close",
                        env={"AGENTICA_SCHEDULERS": "4", "AGENTICA_FLUSH_TIMEOUT_MS": "300"}))
    port = int(vm.next_line())
    with socket.create_connection(("127.0.0.1", port), timeout=scaled(30)):
        assert vm.next_line() == "written"
        assert vm.wait() == 0, vm.stderr_text()
    assert "warning: closed sockets dropped" in vm.stderr_text()



WRITE_TIMEOUT_PROGRAM = """\
def hold(listener: TCP.Listener) -> Result[Void]
  peer = try TCP.accept(listener, 5000)
  _ = IO.gets()
  TCP.close(peer)
  ok()
end

def main() -> Void
  listener = TCP.listen("127.0.0.1", 0).unwrap!
  holder = Task.spawn(&hold, listener)
  socket = TCP.connect("127.0.0.1", TCP.local_port(listener), 5000).unwrap!
  big = "x" * 1048576
  written = TCP.write(socket, big, 300)
  count = 1
  while written.ok? && count < 64
    written = TCP.write(socket, big, 300)
    count += 1
  end

  IO.inspect(written)
  IO.inspect(TCP.flush(socket, 300))
  IO.flush()
  _ = Task.await(holder)
  TCP.close_listener(listener)
end
"""


@pytest.mark.parametrize("schedulers", ["1", "4"])
def test_a_write_over_the_limit_times_out_when_the_peer_reads_nothing_and_closes_the_socket(tmp_path, adopt, schedulers):
    """The peer task reads nothing, so megabyte writes fill the kernel's buffers and then the 64 KiB write buffer: the
    write that leaves it over the limit waits and times out, which closes the socket as a send's timeout does."""
    vm = adopt(start_vm(compile_text(WRITE_TIMEOUT_PROGRAM, "write_timeout", tmp_path), stdin=True,
                        env={"AGENTICA_SCHEDULERS": schedulers}))
    assert 'kind: "net.timeout"' in vm.next_line()
    assert 'kind: "net.closed"' in vm.next_line()
    go(vm)
    assert vm.wait() == 0, vm.stderr_text()


def test_main_returns_while_tasks_wait_on_sockets_and_the_peer_sees_every_socket_close(tmp_path, adopt, node):
    peer, ports = start_peer(adopt, node)
    trace, env = trace_env(tmp_path)
    bytecode = compile_text(EXIT_PROGRAM % (ports["watch"], ports["silent"], ports["silent"]), "exit", tmp_path)
    # Only the VM run is timed: compiling through the CLI can be slow on a busy machine.
    started = time.monotonic()
    result = run_vm(bytecode, env=vm_environment(env))
    assert (result.code, result.stdout) == (0, "<TCP.Socket>\ndone\n"), result.stderr
    assert time.monotonic() - started < scaled(20)
    text = trace.read_text()
    assert re.compile(r" io end code=0 signal=0$", re.M).search(text), text
    assert " io tcp_listen listener=" in text, "listen is traced"
    assert " io tcp_connected socket=" in text, "connect is traced"
    assert peer.next_line() == "closed watch"


CANCEL_PROGRAM = """\
def dial(port: Int) -> Result[TCP.Socket]
  return TCP.connect("127.0.0.1", port, 30000)
end

def wait_accept(listener: TCP.Listener) -> Result[TCP.Socket]
  return TCP.accept(listener, 60000)
end

def parent(listener: TCP.Listener) -> Result[Int]
  Task.spawn(&dial, %d)
  Task.spawn_owning(&wait_accept, listener)
  Task.sleep(0)
  zero = 0
  return ok(1 / zero)
end

def main() -> Void
  listener = Result.unwrap!(TCP.listen("127.0.0.1", 0))
  puts(TCP.local_port(listener))
  puts(Task.await(Task.spawn_owning(&parent, listener)).ok?)
  # The cancelled tasks end as their parked calls let go, not at once.
  rounds = 0
  while Task.pending_count() > 0 && rounds < 500
    Task.sleep(10)
    rounds = rounds + 1
  end
  puts(Task.pending_count())
  IO.flush()
  _ = IO.gets()
end
"""

ECHO_SERVER_PROGRAM = """\
def serve(socket: TCP.Socket) -> Void
  line = TCP.read_line(socket, 20000)
  while Result.ok?(line)
    Result.unwrap!(TCP.send(socket, "#{Result.unwrap!(line)}!\\n", 20000))
    line = TCP.read_line(socket, 20000)
  end
  TCP.close(socket)
end

def main() -> Void
  listener = Result.unwrap!(TCP.listen("%s", 0))
  puts(TCP.local_port(listener))
  IO.flush()
  tasks: List[Task[Void]] = []
  count = 0
  while count < %d
    tasks = List.append(tasks, Task.spawn_owning(&serve, Result.unwrap!(TCP.accept(listener, 20000))))
    count = count + 1
  end
  for task in tasks
    Task.await(task)
  end
  TCP.close_listener(listener)
  puts("served")
  IO.flush()
  _ = IO.gets()
end
"""

DIAL_PROGRAM = """\
struct Call
  host: String
  port: Int
  name: String
end

def call(c: Call) -> Result[String]
  socket = try TCP.connect(c.host, c.port, 10000)
  try TCP.send(socket, "#{c.name}\\n", 10000)
  reply = TCP.read_line(socket, 10000)
  TCP.close(socket)
  return reply
end

def main() -> Void
  tasks: List[Task[Result[String]]] = []
  for k in 0...%d
    tasks = List.append(tasks, Task.spawn(&call, Call(host: "%s", port: %d, name: "c#{k}")))
  end
  for task in tasks
    IO.inspect(Task.await(task))
  end
end
"""


def listener_on(host):
    """A plain Python listener on HOST, port 0, without SO_REUSEADDR."""
    server = socket.socket(socket.AF_INET6 if ":" in host else socket.AF_INET)
    server.bind((host, 0))
    server.listen(64)
    server.settimeout(scaled(20))
    return server


def assert_port_free(host, port):
    """The port can be bound by a socket without SO_REUSEADDR: nothing holds it. The close runs on the VM's I/O
    thread, which on several schedulers may be a moment behind the program's output."""
    deadline = time.monotonic() + scaled(5)
    while True:
        with socket.socket(socket.AF_INET6 if ":" in host else socket.AF_INET) as probe:
            try:
                probe.bind((host, port))
                return
            except OSError:
                if time.monotonic() > deadline:
                    raise
        time.sleep(0.05)


def test_a_crashed_owner_cancels_its_tasks_and_frees_the_listener_port(tmp_path, adopt):
    """A crashed parent cancels its task that dials (its connect job may have finished or not) and the one that owns
    the listener and waits in TCP.accept: the Python peer of the dial sees the socket close (or never sees it), and
    the listener's port is free while the VM still runs."""
    with listener_on("127.0.0.1") as peer:
        trace, env = trace_env(tmp_path)
        vm = adopt(start_vm(compile_text(CANCEL_PROGRAM % peer.getsockname()[1], "cancel", tmp_path), stdin=True, env=env))
        port = int(vm.next_line())
        assert vm.next_line() == "false"
        assert vm.next_line() == "0"
        assert_port_free("127.0.0.1", port)
        peer.settimeout(scaled(2))
        try:
            connection, _ = peer.accept()
        except TimeoutError:
            connection = None
        if connection:
            with connection:
                connection.settimeout(scaled(10))
                try:
                    assert connection.recv(1) == b""
                except (ConnectionResetError, ConnectionAbortedError):
                    pass
        vm.close_stdin()
        assert vm.wait() == 0, vm.stderr_text()
    assert re.compile(r" io end code=0 signal=0$", re.M).search(trace.read_text())


def fragmented_call(host, port, name, replies):
    """One client: its line in three writes, the middle one splitting a UTF-8 sequence."""
    with socket.create_connection((host, port), timeout=scaled(20)) as connection:
        data = ("%s-ñ\n" % name).encode()
        cut = data.index(b"\xc3") + 1
        for piece in (data[:2], data[2:cut], data[cut:]):
            connection.sendall(piece)
            time.sleep(0.01)
        reader = connection.makefile("rb")
        replies[name] = reader.readline().decode()
        connection.shutdown(socket.SHUT_WR)
        replies[name + "/eof"] = reader.read()


def serve_python_clients(tmp_path, adopt, host, count):
    vm = adopt(start_vm(compile_text(ECHO_SERVER_PROGRAM % (host, count), "echo", tmp_path), stdin=True))
    port = int(vm.next_line())
    replies = {}
    threads = [threading.Thread(target=fragmented_call, args=(host, port, "p%d" % k, replies)) for k in range(count)]
    for thread in threads:
        thread.start()
    for thread in threads:
        thread.join(scaled(30))
        assert not thread.is_alive(), "a client hung"
    for k in range(count):
        assert replies.get("p%d" % k) == "p%d-ñ!\n" % k, replies
        assert replies.get("p%d/eof" % k) == b"", replies
    assert vm.next_line() == "served"
    assert_port_free(host, port)
    vm.close_stdin()
    assert vm.wait() == 0, vm.stderr_text()


def test_server_serves_simultaneous_fragmented_python_clients_and_frees_its_port(tmp_path, adopt):
    serve_python_clients(tmp_path, adopt, "127.0.0.1", 12)


def python_echo(server, count):
    """Answers COUNT connections of SERVER at once, one thread each, with `name!`."""
    def answer(connection):
        with connection:
            connection.settimeout(scaled(20))
            reader = connection.makefile("rb")
            line = reader.readline()
            connection.sendall(line.rstrip(b"\n") + b"!\n")
            reader.read()

    threads = []
    for _ in range(count):
        connection, _ = server.accept()
        thread = threading.Thread(target=answer, args=(connection,))
        thread.start()
        threads.append(thread)
    for thread in threads:
        thread.join(scaled(30))
        assert not thread.is_alive(), "a server thread hung"


def dial_python_server(tmp_path, host, count):
    with listener_on(host) as server:
        peer = threading.Thread(target=python_echo, args=(server, count))
        peer.start()
        result = run_text(tmp_path, "dial", DIAL_PROGRAM % (count, host, server.getsockname()[1]))
        peer.join(scaled(30))
        assert not peer.is_alive(), "the Python server hung"
    assert result.code == 0, result.stderr
    assert result.stdout == "".join('ok("c%d!")\n' % k for k in range(count))


def test_simultaneous_client_tasks_talk_to_a_python_server(tmp_path):
    dial_python_server(tmp_path, "127.0.0.1", 12)


def test_ipv6_client_and_server_with_python_peers(tmp_path, adopt):
    require_ipv6()
    dial_python_server(tmp_path, "::1", 3)
    serve_python_clients(tmp_path, adopt, "::1", 3)


BACKLOG_PROGRAM = """\
def wait_accept(listener: TCP.Listener) -> Result[TCP.Socket]
  return TCP.accept(listener, 60000)
end

def parent(listener: TCP.Listener) -> Result[Int]
  Task.spawn(&wait_accept, listener)
  Task.sleep(0)
  zero = 0
  return ok(1 / zero)
end

def answer(socket: TCP.Socket) -> Void
  Result.unwrap!(TCP.send(socket, "answered\\n", 5000))
  TCP.close(socket)
end

def main() -> Void
  listener = Result.unwrap!(TCP.listen("127.0.0.1", 0))
  puts(TCP.local_port(listener))
  IO.flush()
  _ = IO.gets()
  count = 0
  while count < %d
    answer(Result.unwrap!(TCP.accept(listener, 5000)))
    count = count + 1
  end
  IO.inspect(TCP.accept(listener, 50))
  puts(Task.await(Task.spawn(&parent, listener)).ok?)
  IO.flush()
  _ = IO.gets()
  TCP.close_listener(listener)
  IO.inspect(TCP.accept(listener, 1000))
end
"""


def go(vm):
    """One line on the program's stdin: its IO.gets returns."""
    vm.process.stdin.write(b"go\n")
    vm.process.stdin.flush()


def read_reply(client):
    client.settimeout(scaled(10))
    try:
        return client.makefile("rb").readline()
    except (ConnectionResetError, ConnectionAbortedError):
        return b""


def test_listener_takes_every_connection_that_waited_in_its_backlog(tmp_path, adopt):
    """N clients are connected before the program calls TCP.accept: N accepts take all N (Windows reports several
    AcceptEx completions before the first uv_accept). Then, after a timed-out accept and a cancelled one, closing the
    listener with one connection pending makes the next accept return `listener is closed`.

    The cancelled accept leaves the listener's queue at once (#403), so the pending connection waits in the backlog
    until the close drops it: the client reads the end."""
    count = 16
    vm = adopt(start_vm(compile_text(BACKLOG_PROGRAM % count, "backlog", tmp_path), stdin=True))
    port = int(vm.next_line())
    clients = [socket.create_connection(("127.0.0.1", port), timeout=scaled(10)) for _ in range(count)]
    try:
        time.sleep(0.3)
        go(vm)
        assert [read_reply(client) for client in clients] == [b"answered\n"] * count
        assert vm.next_line() == 'error("network: operation timed out", kind: "net.timeout")'
        assert vm.next_line() == "false"
        pending = socket.create_connection(("127.0.0.1", port), timeout=scaled(10))
        clients.append(pending)
        go(vm)
        assert vm.next_line() == 'error("network: listener is closed", kind: "net.closed")'
        assert read_reply(pending) == b""
        vm.close_stdin()
        assert vm.wait() == 0, vm.stderr_text()
    finally:
        for client in clients:
            client.close()


CANCELLED_WAITS_PROGRAM = """\
def wait_accept(listener: TCP.Listener) -> Result[TCP.Socket]
  return TCP.accept(listener, 60000)
end

def wait_line(socket: TCP.Socket) -> Result[String]
  return TCP.read_line(socket, 60000)
end

def main() -> Void
  listener = Result.unwrap!(TCP.listen("127.0.0.1", 0))
  port = TCP.local_port(listener)
  IO.inspect(Task.map([listener], 1, 50, &wait_accept))
  near = Result.unwrap!(TCP.connect("127.0.0.1", port, 5000))
  far = Result.unwrap!(TCP.accept(listener, 5000))
  Result.unwrap!(TCP.send(far, "first\\n", 5000))
  IO.inspect(TCP.read_line(near, 5000))
  IO.inspect(Task.map([near], 1, 50, &wait_line))
  Result.unwrap!(TCP.send(far, "kept\\n", 5000))
  IO.inspect(TCP.read_line(near, 5000))
  TCP.close(near)
  TCP.close(far)
  TCP.close_listener(listener)
end
"""


def test_a_cancelled_accept_or_read_leaves_its_place_at_once(tmp_path):
    """Task.map cancels a task parked in TCP.accept, then one parked in TCP.read_line, at their 50 ms deadline, long
    before their own 60 s one. Each wait leaves the listener's queue or the reader slot at once (#403): the next
    connection goes to the live accept, and the line sent after the cancel reaches the next read. Before, the dead
    accept took the connection and closed it, and the dead read kept the reader lock, so both live calls timed out."""
    result = run_text(tmp_path, "cancelled_waits", CANCELLED_WAITS_PROGRAM)
    assert (result.code, result.stdout) == (0, '[error("task: timed out", kind: "task.timeout")]\nok("first")\n'
                                               '[error("task: timed out", kind: "task.timeout")]\nok("kept")\n'), result.stderr


SHARED_READERS_PROGRAM = """\
def reader(socket: TCP.Socket) -> Result[List[String]]
  seen: List[String] = []
  line = TCP.read_line(socket, 30000)
  while line.ok?
    text = line.unwrap!
    seen = seen.push("#{text.split(":")[0]} #{text.length}")
    line = TCP.read_line(socket, 30000)
  end

  ok(seen)
end

def main() -> Void
  readers = System.args()[0].to_i!
  cancel_ms = System.args()[1].to_i!
  listener = TCP.listen("127.0.0.1", 0).unwrap!
  puts(TCP.local_port(listener))
  IO.flush()
  socket = TCP.accept(listener, 30000).unwrap!
  if cancel_ms > 0
    first = Task.map([socket], 1, cancel_ms) do |s| TCP.read_line(s, 30000) end
    case first[0]
      ok(text) -> puts("#{text.split(":")[0]} #{text.length}")
      error(e) -> _ = e
    end

  end

  TCP.send(socket, "go\\n", 30000).unwrap!
  jobs = (1..readers).to_a.map do |_k: Int| Task.spawn(&reader, socket) end
  for job in jobs
    for item in Task.await(job).unwrap!
      puts(item)
    end

  end

end
"""


def shared_readers(test):
    if given is None:
        return lambda tmp_path_factory: require(False, "hypothesis is required (poetry install --only test --no-root)")
    shapes = st.tuples(st.sampled_from([0, 1, 2, 5, 100, 4095, 4096, 65535, 65536, 70000]), st.booleans())
    return settings(max_examples=300 if SLOW else 8)(given(
        lines=st.lists(shapes, min_size=1, max_size=30), final_newline=st.booleans(), readers=st.integers(1, 6),
        cancel_ms=st.sampled_from([0, 1, 2, 3]), schedulers=st.integers(2, 8),
        chunk=st.sampled_from([1, 7, 1000, 65536, 10**7]))(test))


@shared_readers
def test_tasks_sharing_a_socket_read_every_line_once_through_a_cancelled_read(tmp_path_factory, lines, final_newline,
                                                                              readers, cancel_ms, schedulers, chunk):
    """A Task.map item cancelled in its TCP.read_line, then several tasks reading lines of one socket: every line the
    peer sent reaches exactly one reader, whole (#2170). A line used to go to the cancelled read."""
    data = [b"%d:" % k + b"x" * size + (b"\r\n" if crlf else b"\n") for k, (size, crlf) in enumerate(lines)]
    if not final_newline:
        data[-1] = data[-1].rstrip(b"\r\n")
    payload = b"".join(data)
    bytecode = compile_text(SHARED_READERS_PROGRAM, "shared_readers", tmp_path_factory.mktemp("readers"))
    vm = subprocess.Popen([*vm_command(), "--schedulers", str(schedulers), "--", str(bytecode), str(readers),
                           str(cancel_ms)], stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                          env=vm_environment(), text=True)
    try:
        port = int(vm.stdout.readline())

        def peer():
            with socket.create_connection(("127.0.0.1", port)) as s:
                go = b""
                while len(go) < 3:
                    piece = s.recv(3 - len(go))
                    assert piece, go
                    go += piece
                assert go == b"go\n"
                for at in range(0, len(payload), chunk):
                    s.sendall(payload[at:at + chunk])
                s.shutdown(socket.SHUT_WR)
                while s.recv(65536):
                    pass

        sender = threading.Thread(target=peer)
        sender.start()
        out, err = vm.communicate(timeout=scaled(120))
        sender.join()
    finally:
        if vm.poll() is None:
            vm.kill()
            vm.wait()
    assert vm.returncode == 0, err
    got = sorted(tuple(map(int, line.split())) for line in out.splitlines())
    assert got == sorted((k, len(b"%d:" % k) + size) for k, (size, _) in enumerate(lines))


IDLE_PROGRAM = """\
def wait_bytes(socket: TCP.Socket) -> Result[Bytes]
  return TCP.recv_bytes(socket, 16)
end

def main() -> Void
  listener = TCP.listen("127.0.0.1", 0).unwrap!
  puts(TCP.local_port(listener))
  IO.flush()
  readers = (1..%d).to_a.map do |_i: Int|
    Task.spawn_owning(&wait_bytes, TCP.accept(listener, 10000).unwrap!)
  end
  puts("waiting")
  IO.flush()
  sizes = readers.map do |reader: Task[Result[Bytes]]| Task.await(reader).unwrap!.size end
  puts(sizes.sum)
  TCP.close_listener(listener)
end
"""


def children_cpu_seconds():
    """The CPU time of this process's ended children, or None where Python has no resource module (Windows)."""
    try:
        import resource
    except ImportError:
        return None
    usage = resource.getrusage(resource.RUSAGE_CHILDREN)
    return usage.ru_utime + usage.ru_stime


def test_reads_without_a_timeout_wait_for_idle_python_clients_without_using_the_cpu(tmp_path, adopt):
    """Many tasks wait in TCP.recv_bytes with no timeout while their Python clients stay idle: no timer closes a
    socket, the waits cost no CPU (a busy loop would cost about the idle time; measured where Python can), and each
    ends with the client's byte or, for a client that closes, with empty Bytes."""
    count, idle_seconds = 20, 2.0
    vm = adopt(start_vm(compile_text(IDLE_PROGRAM % count, "idle", tmp_path)))
    before = children_cpu_seconds()
    port = int(vm.next_line())
    clients = [socket.create_connection(("127.0.0.1", port), timeout=scaled(10)) for _ in range(count)]
    try:
        assert vm.next_line() == "waiting"
        time.sleep(idle_seconds)
        for index, client in enumerate(clients):
            if index % 2:
                client.sendall(b"x")
            else:
                client.close()
        assert vm.next_line() == str(count // 2)
        assert vm.wait() == 0, vm.stderr_text()
    finally:
        for client in clients:
            client.close()
    if before is not None:
        cpu = children_cpu_seconds() - before
        assert cpu < idle_seconds / 2, cpu


DNS_PROGRAM = """\
def main() -> Void
  IO.inspect(DNS.lookup("localhost"))
  IO.inspect(DNS.lookup("localhost", 5000))
end
"""

NODE_LOOKUP = ("require('dns').lookup('localhost', {all: true, hints: 0, verbatim: true}, (error, found) => "
               "{ if (error) throw error; console.log(JSON.stringify(found.map(item => item.address))) })")


def test_dns_lookup_of_localhost_gives_the_addresses_python_and_node_get_from_the_system_resolver(tmp_path, node):
    # The resolver's order without duplicates; an IPv6 scope id is not part of the text.
    seen = []
    for *_, address in socket.getaddrinfo("localhost", None, type=socket.SOCK_STREAM):
        text = address[0].split("%")[0]
        if text not in seen:
            seen.append(text)
    node_seen = json.loads(run([node, "-e", NODE_LOOKUP]).stdout)
    assert node_seen == seen
    result = run_text(tmp_path, "dns", DNS_PROGRAM)
    assert (result.code, result.stderr) == (0, ""), result
    assert result.stdout == ("ok(%s)\n" % json.dumps(seen)) * 2
