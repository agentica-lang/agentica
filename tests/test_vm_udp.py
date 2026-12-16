"""The UDP builtins of the VM against a Python peer (the standard library's socket module).

Everything is on 127.0.0.1 or ::1 with port 0. The goldens udp-echo and udp-errors are their own peers; these cases
need a peer the VM does not control: the sender's address, a large datagram, a burst over the system's receive
buffer, and IPv6.
"""
import errno
import socket
import time

import pytest

from tests.agentica_test import TARGET_OS, compile_text, host_only, scaled, start_vm
from tests.test_vm_tcp import require_ipv6

# Echoes each datagram to its sender and prints what it got: the length, the sender's address and port, or the error
# kind. It stops at "stop". max_bytes is the first argument.
ECHO_PROGRAM = """\
def main() -> Void
  socket = UDP.bind(System.args()[0], 0).unwrap!
  puts(UDP.local_port(socket))
  IO.flush()
  max = System.args()[1].to_i!
  while true
    case UDP.recvfrom(socket, max, 30000)
      ok(got) ->
        if got.data == "stop".bytes
          UDP.close(socket)
          return
        end

        puts("#{got.data.size} #{got.host} #{got.port}")
        IO.flush()
        UDP.send(socket, got.data, got.host, got.port, 5000).unwrap!
      error(err) ->
        puts(err.kind)
        IO.flush()
    end

  end

end
"""


def echo_case(tmp_path, adopt, host, family, max_bytes, payloads):
    vm = adopt(start_vm(compile_text(ECHO_PROGRAM, "udp_echo", tmp_path), host, str(max_bytes)))
    port = int(vm.next_line())
    seen = []
    with socket.socket(family, socket.SOCK_DGRAM) as peer:
        peer.bind((host, 0))
        peer.settimeout(scaled(10))
        mine = peer.getsockname()[1]
        for data in payloads:
            peer.sendto(data, (host, port))
            line = vm.next_line()
            seen.append(line)
            if line.startswith("net."):
                continue
            assert line == "%d %s %d" % (len(data), host, mine)
            echoed, sender = peer.recvfrom(65535)
            assert (echoed, sender[1]) == (data, port)
        peer.sendto(b"stop", (host, port))
    assert vm.wait() == 0, vm.stderr_text()
    return seen


def test_datagrams_of_every_byte_value_empty_and_large_round_trip_with_a_python_peer(tmp_path, adopt):
    # 9000 bytes, over the loopback MTU of some systems, so the datagram is fragmented; macOS sends at most 9216.
    payloads = [b"", bytes(range(256)) * 4, b"\x00" * 9000]
    echo_case(tmp_path, adopt, "127.0.0.1", socket.AF_INET, 65535, payloads)


def test_a_datagram_over_max_bytes_is_an_error_and_the_next_one_comes_whole(tmp_path, adopt):
    seen = echo_case(tmp_path, adopt, "127.0.0.1", socket.AF_INET, 1000, [b"x" * 1001, b"y" * 1000])
    assert seen == ["net.too_large", "1000 127.0.0.1 %s" % seen[1].split()[2]]


def test_ipv6_datagrams_round_trip_with_a_python_peer(tmp_path, adopt):
    require_ipv6()
    echo_case(tmp_path, adopt, "::1", socket.AF_INET6, 65535, [b"six", bytes(range(256))])


WAITS_PROGRAM = """\
def wait(socket: UDP.Socket) -> Result[UDP.Datagram]
  UDP.recvfrom(socket, 100, 60000)
end

def text(result: Result[UDP.Datagram]) -> String
  case result
    ok(got) -> got.data.decode("UTF-8").unwrap!
    error(err) -> err.kind
  end

end

def main() -> Void
  socket = UDP.bind("127.0.0.1", 0).unwrap!
  puts(UDP.local_port(socket))
  IO.flush()
  puts(text(UDP.recvfrom(socket, 100, 50)))
  IO.inspect(Task.map([socket], 1, 50) do |s: UDP.Socket| UDP.recvfrom(s, 100, 60000) end)
  IO.flush()
  puts(text(UDP.recvfrom(socket, 100, 30000)))
  waiter = Task.spawn(&wait, socket)
  Task.sleep(50)
  UDP.close(socket)
  puts(text(Task.await(waiter)))
end
"""


def test_a_timeout_or_a_cancel_while_waiting_loses_no_datagram_and_a_close_ends_the_wait(tmp_path, adopt):
    vm = adopt(start_vm(compile_text(WAITS_PROGRAM, "udp_waits", tmp_path)))
    port = int(vm.next_line())
    assert vm.next_line() == "net.timeout"
    assert vm.next_line() == '[error("task: timed out", kind: "task.timeout")]'
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as peer:
        peer.sendto(b"after the cancel", ("127.0.0.1", port))
    assert vm.next_line() == "after the cancel"
    assert vm.next_line() == "net.closed"
    assert vm.wait() == 0, vm.stderr_text()


BURST_PROGRAM = """\
def main() -> Void
  socket = UDP.bind("127.0.0.1", 0).unwrap!
  puts(UDP.local_port(socket))
  IO.flush()
  _ = IO.gets
  count = 0
  last = -1
  ordered = true
  got = UDP.recvfrom(socket, 2000, 500)
  while got.ok?
    seq = got.unwrap!.data.slice(0, 8).decode("UTF-8").unwrap!.to_i!
    ordered = ordered and seq > last
    last = seq
    count += 1
    got = UDP.recvfrom(socket, 2000, 500)
  end

  puts("#{count} #{ordered}")
  IO.flush()
  puts(UDP.recvfrom(socket, 2000, 30000).unwrap!.data.decode("UTF-8").unwrap!)
end
"""


def test_a_burst_over_the_receive_buffer_is_dropped_by_the_system_and_the_socket_goes_on(tmp_path, adopt):
    """Nothing reads while the peer sends, so the system's buffer is the queue: it keeps what fits, in order, and drops
    the rest; the VM holds no datagram of its own and does not stall."""
    sent = 4000
    vm = adopt(start_vm(compile_text(BURST_PROGRAM, "udp_burst", tmp_path), stdin=True))
    port = int(vm.next_line())
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as peer:
        for seq in range(sent):
            try:
                peer.sendto(b"%08d" % seq + b"x" * 1392, ("127.0.0.1", port))
            except OSError as error:  # macOS refuses a send while its interface queue is full
                if error.errno != errno.ENOBUFS:
                    raise
        vm.process.stdin.write(b"go\n")
        vm.process.stdin.flush()
        count, ordered = vm.next_line().split()
        assert 0 < int(count) < sent and ordered == "true", (count, ordered)
        peer.sendto(b"after the burst", ("127.0.0.1", port))
        assert vm.next_line() == "after the burst"
    assert vm.wait() == 0, vm.stderr_text()


SHARED_READERS_PROGRAM = """\
def reader(socket: UDP.Socket) -> List[Int]
  seen: List[Int] = []
  got = UDP.recvfrom(socket, 100, 1000)
  while got.ok?
    seen = seen.push(got.unwrap!.data.decode("UTF-8").unwrap!.to_i!)
    got = UDP.recvfrom(socket, 100, 1000)
  end

  seen
end

def main() -> Void
  socket = UDP.bind("127.0.0.1", 0).unwrap!
  puts(UDP.local_port(socket))
  IO.flush()
  cancelled = Task.map([socket, socket, socket], 3, 5) do |s: UDP.Socket| UDP.recvfrom(s, 100, 60000) end
  jobs = (1..4).to_a.map do |_k: Int| Task.spawn(&reader, socket) end
  puts("ready")
  IO.flush()
  seen: List[Int] = []
  for item in cancelled
    case item
      ok(got) -> seen = seen.push(got.data.decode("UTF-8").unwrap!.to_i!)
      error(_) -> seen = seen
    end

  end

  for job in jobs
    seen = seen.concat(Task.await(job))
  end

  texts = seen.sort.map do |n: Int| n.to_s end
  puts(texts.join(","))
end
"""


@pytest.mark.parametrize("schedulers", ["1", "4"])
def test_tasks_sharing_a_socket_read_every_datagram_once_through_cancelled_reads(tmp_path, adopt, schedulers):
    """Three reads cancelled while they wait, then four tasks reading one socket: each datagram reaches exactly one
    read, none is lost to a cancelled one."""
    sent = 200
    vm = adopt(start_vm(compile_text(SHARED_READERS_PROGRAM, "udp_shared", tmp_path),
                        env={"AGENTICA_SCHEDULERS": schedulers}))
    port = int(vm.next_line())
    assert vm.next_line() == "ready"
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as peer:
        for seq in range(sent):
            peer.sendto(b"%d" % seq, ("127.0.0.1", port))
    assert vm.next_line() == ",".join(str(seq) for seq in range(sent))
    assert vm.wait() == 0, vm.stderr_text()


# Reads cancelled by a 1 ms Task.map deadline while datagrams arrive. A read served on the I/O thread just before its
# cancel gives the datagram back, so none is taken twice. At one scheduler a cancel always lands before the reader's
# turn, so none is lost either; at four, one that lands after the read returned loses its datagram with the task
# (site/content/library/concurrency/task.md). The loop ends at the "end" datagram, or 3 s after the last arrival when a
# cancel lost that one.
CANCEL_RACE_PROGRAM = """\
def take(seen: List[Int], item: Result[UDP.Datagram]) -> List[Int]
  case item
    ok(got) -> seen.push(got.data.decode("UTF-8").unwrap!.to_i.unwrap_or(-1))
    error(_) -> seen
  end

end

def main() -> Void
  socket = UDP.bind("127.0.0.1", 0).unwrap!
  puts(UDP.local_port(socket))
  IO.flush()
  seen: List[Int] = []
  last = Time.monotonic_ms
  while not seen.include?(-1) and Time.monotonic_ms - last < 3000
    before = seen.size
    round = Task.map([socket, socket], 2, 1) do |s: UDP.Socket| UDP.recvfrom(s, 100, 60000) end
    for item in round
      seen = take(seen, item)
    end

    seen = take(seen, UDP.recvfrom(socket, 100, 1))
    if seen.size > before
      last = Time.monotonic_ms
    end

  end

  numbers = seen.select do |n: Int| n >= 0 end
  texts = numbers.sort.map do |n: Int| n.to_s end
  puts(texts.join(","))
end
"""


@pytest.mark.parametrize("schedulers", ["1", "4"])
def test_reads_cancelled_while_datagrams_arrive_take_none_twice(tmp_path, adopt, schedulers):
    sent = 300
    vm = adopt(start_vm(compile_text(CANCEL_RACE_PROGRAM, "udp_cancel_race", tmp_path),
                        env={"AGENTICA_SCHEDULERS": schedulers}))
    port = int(vm.next_line())
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as peer:
        for seq in range(sent):
            peer.sendto(b"%d" % seq, ("127.0.0.1", port))
            time.sleep(0.001)
        peer.sendto(b"end", ("127.0.0.1", port))
    seen = [int(text) for text in vm.next_line().split(",") if text]
    assert vm.wait() == 0, vm.stderr_text()
    assert len(seen) == len(set(seen)) and set(seen) <= set(range(sent)), seen
    if schedulers == "1":
        assert seen == list(range(sent))
    # 25 runs, 8 at once, lost at most 18 of 300; the floor allows four times that, and fails a run that reads nothing.
    assert len(seen) >= sent * 3 // 4, len(seen)


# A connect while a read waits: the read then takes only the peer's datagrams. A second socket has a stranger's
# datagram queued before its connect; after the connect the read skips it.
CONNECT_PROGRAM = """\
def wait(socket: UDP.Socket) -> Result[UDP.Datagram]
  UDP.recvfrom(socket, 100, 30000)
end

def text(result: Result[UDP.Datagram]) -> String
  case result
    ok(got) -> "#{got.data.decode("UTF-8").unwrap!} #{got.port}"
    error(err) -> err.kind
  end

end

def main() -> Void
  peer = System.args()[0].to_i!
  first = UDP.bind("127.0.0.1", 0).unwrap!
  second = UDP.bind("127.0.0.1", 0).unwrap!
  puts("#{UDP.local_port(first)} #{UDP.local_port(second)}")
  IO.flush()
  waiter = Task.spawn(&wait, first)
  Task.sleep(50)
  UDP.connect(first, "127.0.0.1", peer, 5000).unwrap!
  UDP.send(first, "hello".bytes, 5000).unwrap!
  puts("connected")
  IO.flush()
  puts(text(Task.await(waiter)))
  puts(text(UDP.recvfrom(first, 100, 200)))
  IO.flush()
  _ = IO.gets
  UDP.connect(second, "localhost", peer, 5000).unwrap!
  puts("connected")
  IO.flush()
  puts(text(UDP.recvfrom(second, 100, 30000)))
end
"""


def test_a_connected_socket_sends_to_its_peer_and_takes_only_the_peers_datagrams(tmp_path, adopt):
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as peer, \
            socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as stranger:
        peer.bind(("127.0.0.1", 0))
        peer.settimeout(scaled(10))
        mine = peer.getsockname()[1]
        vm = adopt(start_vm(compile_text(CONNECT_PROGRAM, "udp_connect", tmp_path), str(mine), stdin=True))
        first, second = (int(port) for port in vm.next_line().split())
        assert vm.next_line() == "connected"
        data, sender = peer.recvfrom(100)
        assert (data, sender) == (b"hello", ("127.0.0.1", first))
        stranger.sendto(b"stranger", ("127.0.0.1", first))
        peer.sendto(b"peer", ("127.0.0.1", first))
        assert vm.next_line() == "peer %d" % mine
        assert vm.next_line() == "net.timeout"
        stranger.sendto(b"early", ("127.0.0.1", second))
        vm.process.stdin.write(b"go\n")
        vm.process.stdin.flush()
        assert vm.next_line() == "connected"
        peer.sendto(b"late", ("127.0.0.1", second))
        assert vm.next_line() == "late %d" % mine
    assert vm.wait() == 0, vm.stderr_text()


# The peer of a connected socket is the address the system connected to, which may not be the text the program gave:
# "0.0.0.0" connects to this host, and a zone on "::1" is dropped. Replies from the peer must still come in.
PEER_TEXT_PROGRAM = """\
def main() -> Void
  socket = UDP.bind(System.args()[0], 0).unwrap!
  UDP.connect(socket, System.args()[1], System.args()[2].to_i!, 5000).unwrap!
  UDP.send(socket, "ping".bytes, 5000).unwrap!
  case UDP.recvfrom(socket, 100, 5000)
    ok(got) -> puts(got.host)
    error(err) -> puts(err.kind)
  end

end
"""


@host_only(TARGET_OS != "linux", "connecting to the any address, and the loopback interface named lo, are Linux's")
@pytest.mark.parametrize("bound, given, family", [
    ("127.0.0.1", "0.0.0.0", socket.AF_INET),
    ("::1", "::", socket.AF_INET6),
    ("::1", "::1%lo", socket.AF_INET6),
])
def test_a_connected_socket_takes_replies_from_the_address_the_system_connected_to(tmp_path, adopt, bound, given,
                                                                                    family):
    if family == socket.AF_INET6:
        require_ipv6()
    with socket.socket(family, socket.SOCK_DGRAM) as peer:
        peer.bind((bound, 0))
        peer.settimeout(scaled(10))
        vm = adopt(start_vm(compile_text(PEER_TEXT_PROGRAM, "udp_peer_text", tmp_path), bound, given,
                            str(peer.getsockname()[1])))
        data, sender = peer.recvfrom(100)
        assert data == b"ping"
        peer.sendto(b"pong", sender[:2])
        assert vm.next_line() == bound
    assert vm.wait() == 0, vm.stderr_text()
