"""DNS.lookup against a stand-in resolver (fixtures/dns_shim.c), so no DNS server is needed.

The shim is an LD_PRELOAD library, so this module runs on Linux only (tools/conformance.py lists it). The case that
needs only the system resolver, `localhost`, is in test_vm_tcp.py and runs on every system.
"""
import errno
import os
import subprocess

import pytest

from tests.agentica_test import FIXTURES, TARGET_OS, compile_text, run_vm, tool, vm_environment, host_only

# The shim's "slow" lookups sleep DNS_SHIM_MS on a pool thread: the first one is still running when its deadline
# passes, the second when its task is cancelled. The program then stays alive past the end of both, when libuv calls
# back into the given-up lookups (a use after free before the fix: a crash, or an ASan report).
PROGRAM = """\
def slow() -> Void
  IO.inspect(DNS.lookup("slow.cancelled", 10000))
end

def main() -> Void
  IO.inspect(DNS.lookup("dup.test"))
  IO.inspect(DNS.lookup("missing.test"))
  IO.inspect(DNS.lookup("slow.expires", 200))
  task = Task.spawn(&slow)
  Task.sleep(100)
  Task.cancel(task)
  Task.sleep(1500)
  IO.inspect(DNS.lookup("127.0.0.1"))
  puts("end")
end
"""


# With one pool thread, "slow.running" takes it and "slow.queued" waits behind it; both tasks are cancelled then. The
# queued lookup must leave the queue (uv_cancel) and never reach getaddrinfo; the running one ends on its thread.
QUEUED_PROGRAM = """\
def running() -> Void
  IO.inspect(DNS.lookup("slow.running", 10000))
end

def queued() -> Void
  IO.inspect(DNS.lookup("slow.queued", 10000))
end

def main() -> Void
  a = Task.spawn(&running)
  Task.sleep(50)
  b = Task.spawn(&queued)
  Task.sleep(100)
  Task.cancel(b)
  Task.cancel(a)
  Task.sleep(1500)
  IO.inspect(DNS.lookup("127.0.0.1"))
  puts("end")
end
"""

LINUX_ONLY = host_only(TARGET_OS != "linux", "the stand-in resolver is an LD_PRELOAD library "
                                "of glibc's getaddrinfo, which macOS and Windows do not load")


def run_with_shim(tmp_path, name, program, env=None):
    """Runs `program` with the stand-in resolver in front of the system's; its slow lookups take 1000 ms."""
    shim = tmp_path / "dns_shim.so"
    subprocess.run([tool("cc"), "-shared", "-fPIC", "-O1", "-o", str(shim), str(FIXTURES / "dns_shim.c"), "-ldl"],
                   check=True)
    # An ASan VM checks that its runtime comes first among the loaded libraries; the shim only wraps getaddrinfo.
    asan = ":".join(filter(None, [os.environ.get("ASAN_OPTIONS"), "verify_asan_link_order=0"]))
    preload = ":".join(filter(None, [str(shim), os.environ.get("LD_PRELOAD")]))
    full = {"LD_PRELOAD": preload, "DNS_SHIM_MS": "1000", "ASAN_OPTIONS": asan, **(env or {})}
    return run_vm(compile_text(program, name, tmp_path), env=vm_environment(full))


@LINUX_ONLY
def test_dns_lookup_removes_duplicates_reports_not_found_and_survives_a_lookup_given_up_while_it_runs(tmp_path):
    result = run_with_shim(tmp_path, "dns_shim", PROGRAM)
    assert (result.code, result.stderr) == (0, ""), result
    assert result.stdout.splitlines() == [
        'ok(["127.0.0.2", "127.0.0.1"])',
        'error("network: host not found\\n  host: missing.test\\n  system error: unknown node or service", kind: "net.host_not_found", '
        'details: {"host": "missing.test"})',
        'error("network: operation timed out", kind: "net.timeout")',
        'ok(["127.0.0.1"])',
        "end",
    ]


@LINUX_ONLY
def test_dns_lookup_cancelled_while_queued_for_a_pool_thread_never_runs(tmp_path):
    log = tmp_path / "started.txt"
    result = run_with_shim(tmp_path, "dns_queued", QUEUED_PROGRAM,
                           env={"UV_THREADPOOL_SIZE": "1", "DNS_SHIM_LOG": str(log)})
    assert (result.code, result.stderr) == (0, ""), result
    assert result.stdout.splitlines() == ['ok(["127.0.0.1"])', "end"]
    assert log.read_text().splitlines() == ["slow.running"]


# "mixed" lists an IPv6 address no interface has, then 127.0.0.1: a bind by name tries each address on a fresh socket,
# so the IPv6 failure leaves the IPv4 bind free; when every address fails, the error is the IPv4 one (in use).
UDP_BIND_PROGRAM = """\
def main() -> Void
  socket = UDP.bind("mixed", 0).unwrap!
  port = UDP.local_port(socket)
  puts(port > 0)
  IO.inspect(UDP.bind("mixed", port))
  UDP.send(socket, "hi".bytes, "127.0.0.1", port, 1000).unwrap!
  IO.inspect(UDP.recvfrom(socket, 10, 5000).unwrap!.host)
end
"""


@LINUX_ONLY
def test_udp_bind_by_name_falls_back_to_the_next_address_and_keeps_the_meaningful_error(tmp_path):
    result = run_with_shim(tmp_path, "udp_bind_mixed", UDP_BIND_PROGRAM)
    assert (result.code, result.stderr) == (0, ""), result
    lines = result.stdout.splitlines()
    assert lines[0] == "true"
    assert 'kind: "net.failed", code: %d,' % errno.EADDRINUSE in lines[1], lines[1]
    assert lines[2] == '"127.0.0.1"'


# A connect cancelled while "late.test" resolves (1000 ms) must not connect when the lookup ends: the socket then still
# sends to any address. With one pool thread, "late.wait" runs after "late.test", so its end shows that the connect's
# lookup ended and its callback ran.
UDP_CONNECT_CANCELLED_PROGRAM = """\
def main() -> Void
  socket = UDP.bind("127.0.0.1", 0).unwrap!
  other = UDP.bind("127.0.0.1", 0).unwrap!
  port = UDP.local_port(other)
  task = Task.spawn do UDP.connect(socket, "late.test", port, 10000) end
  Task.sleep(100)
  Task.cancel(task)
  IO.inspect(DNS.lookup("late.wait", 10000))
  IO.inspect(UDP.send(socket, "x".bytes, "127.0.0.1", port, 1000))
end
"""


@LINUX_ONLY
def test_udp_connect_cancelled_during_its_lookup_does_not_connect(tmp_path):
    log = tmp_path / "started.txt"
    result = run_with_shim(tmp_path, "udp_connect_cancelled", UDP_CONNECT_CANCELLED_PROGRAM,
                           env={"UV_THREADPOOL_SIZE": "1", "DNS_SHIM_LOG": str(log)})
    assert (result.code, result.stderr) == (0, ""), result
    assert result.stdout.splitlines() == ['ok(["127.0.0.1"])', "ok()"]
    assert log.read_text().splitlines() == ["late.test", "late.wait"]
