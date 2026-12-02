"""Non-destructive OS builtin tests for private files, metadata, locks and process state.

Mutating Path.remove/Path.rename and private-bytecode-consumption regressions live in
`tests/test_vm_os_remove.py`; local runs require the physical Docker sandbox, while
GitHub Actions runs them in per-job scratch after checking the runner boundary.
"""
import os
import signal
import socket
import stat

import pytest

from tests.agentica_test import WINDOWS, host_only, run_vm, start_vm, vm_binary, vm_environment
from tests.vm_os_support import CONTENTION_PROGRAM, compile_work_text, root, run_program, symlink, work

MODES_PROGRAM = """\
def main() -> Void
  base = System.args()[0]
  dir = base + "/private"
  IO.inspect(Dir.mkdir_private(dir, 5000).ok?)
  IO.inspect(Dir.mkdir_private(dir, 5000).ok?)
  IO.inspect(Dir.mkdir_private(base + "/no/such/parent", 5000).ok?)
  path = dir + "/secret.bin"
  file = Result.unwrap!(File.open(path, "create_private", 5000))
  IO.inspect(File.write(file, "top secret\\n", 5000).ok?)
  IO.inspect(File.write_bytes(file, Bytes.from_list([1, 2, 255]).unwrap!, 5000).ok?)
  IO.inspect(File.close(file, 5000).ok?)
  IO.inspect(File.open(path, "create_private", 5000).ok?)
  IO.inspect(File.open(base + "/missing/child", "create_private", 5000).ok?)
  IO.inspect(File.open(path, "readwrite", 5000))
end
"""

DANGLING_PROGRAM = """\
def main() -> Void
  IO.inspect(File.open(System.args()[0] + "/dangling", "create_private", 5000).ok?)
end
"""

LSTAT_PROGRAM = """\
def show(label: String, r: Result[File.Info]) -> Void
  if r.ok?
    info = Result.unwrap!(r)
    puts("#{label} #{info.kind} #{info.size_bytes} #{info.mode} #{info.user_id} #{info.group_id} #{info.modified_seconds}")
  else
    puts("#{label} error")
  end
end

def main() -> Void
  base = System.args()[0]
  for name in System.args().drop(1)
    show("lstat " + name, File.lstat(base + "/" + name, 5000))
    show("stat " + name, File.stat(base + "/" + name, 5000))
  end
end
"""

LOCK_PROGRAM = """\
def main() -> Void
  path = System.args()[0]
  first = Result.unwrap!(File.open(path, "create_private", 5000))
  second = Result.unwrap!(File.open(path, "read", 5000))
  IO.inspect(File.try_lock(first, 5000))
  IO.inspect(File.try_lock(first, 5000))
  IO.inspect(File.try_lock(second, 5000))
  IO.inspect(File.close(first, 5000).ok?)
  IO.inspect(File.try_lock(second, 5000))
  IO.inspect(File.try_lock(first, 5000).ok?)
  IO.inspect(File.try_lock(second, 0).ok?)
end
"""

# The File.try_lock example of the library page, on a lock file that exists; the write shows the handle still appends.
APPEND_LOCK_PROGRAM = """\
def main() -> Void
  path = System.args()[0]
  file = File.open(path, "append", 1000).unwrap!
  other = File.open(path, "append", 1000).unwrap!
  IO.inspect(File.try_lock(file, 1000))
  IO.inspect(File.try_lock(other, 1000))
  IO.inspect(File.write(file, "tail", 1000).ok?)
  IO.inspect(File.close(file, 1000).ok?)
  IO.inspect(File.try_lock(other, 1000))
end
"""

DEVICE_LOCK_PROGRAM = """\
def main() -> Void
  device = Result.unwrap!(File.open("/dev/null", "read", 5000))
  IO.inspect(File.try_lock(device, 5000))
  fifo = Result.unwrap!(File.open(System.args()[0] + "/fifo", "read", 5000))
  IO.inspect(File.try_lock(fifo, 5000))
end
"""

# The driver's protocol: make a private directory under a temporary name, lock a file in it, then rename it to its
# final name; the lock follows the file, so a sweep that finds the final name always finds it locked.
# Races for one target name: the argument is the source, the target is shared.
ENV_PROGRAM = """\
def main() -> Void
  puts("own #{Result.unwrap!(System.env("AGENTICA_VM_METRICS"))} #{Result.unwrap!(System.env("AGENTICA_VM_METRICS_FILE"))}")
  p = Result.unwrap!(Process.spawn_captured("env", [], Process.Options(timeout_ms: 5000)))
  out = Result.unwrap!(Process.output(p, 10000))
  for line in out.stdout.split("\\n")
    if line.start_with?("AGENTICA_VM_METRICS") or line.start_with?("OTHER_VARIABLE=")
      puts(line)
    end
  end
end
"""

def test_private_create_and_mkdir_set_owner_only_modes_and_never_reuse_a_path(root, work):
    # With umask 0 only the mode the VM asks for can explain 0600 and 0700. Windows has no mode bits, so it checks the
    # results and the contents only (test_windows_metadata_and_locks.py checks that private entries report owner 0).
    old_umask = None if WINDOWS else os.umask(0)
    try:
        lines = run_program(root, work, MODES_PROGRAM, "modes", root)
        assert lines[:8] == ["true", "false", "false", "true", "true", "true", "false", "false"]
        assert lines[8] == 'error("filesystem: mode must be read, write, append, create_private, or temp", kind: "argument")'
        secret = root / "private" / "secret.bin"
        if not WINDOWS:
            assert stat.S_IMODE((root / "private").stat().st_mode) == 0o700
            assert stat.S_IMODE(secret.stat().st_mode) == 0o600
        assert secret.read_bytes() == b"top secret\n\x01\x02\xff"
        assert not (root / "no").exists()
    finally:
        if old_umask is not None:
            os.umask(old_umask)

def test_create_private_never_follows_a_dangling_link(root, work):
    symlink(root / "dangling-target", root / "dangling")
    assert run_program(root, work, DANGLING_PROGRAM, "dangling", root) == ["false"]
    # O_EXCL does not follow the dangling link, so the target was not created through it.
    assert not (root / "dangling-target").exists()
    assert (root / "dangling").is_symlink()

def ftype(mode):
    """The kind File.stat reports for a mode: Ruby's File::Stat#ftype name, read here from Python's stat module."""
    kinds = [(stat.S_ISREG, "file"), (stat.S_ISDIR, "directory"), (stat.S_ISLNK, "link"), (stat.S_ISFIFO, "fifo"),
             (stat.S_ISSOCK, "socket"), (stat.S_ISCHR, "characterSpecial"), (stat.S_ISBLK, "blockSpecial")]
    return next((kind for test, kind in kinds if test(mode)), "unknown")

def test_lstat_describes_links_themselves_and_reports_kind_size_and_time_like_python(root, work):
    # Mode, owner and group are POSIX facts: Windows compares the kind, the size and the time only
    # (test_windows_metadata_and_locks.py checks its read-only attribute and owner 0).
    (root / "file").write_text("hello")
    (root / "dir").mkdir()
    symlink("file", root / "link-file")
    symlink("dir", root / "link-dir", directory=True)
    symlink("nowhere", root / "dangling")
    names = ["file", "dir", "link-file", "link-dir", "dangling", "missing"]
    if not WINDOWS:
        os.chmod(root / "file", 0o640)
        (root / "sticky").mkdir()
        os.chmod(root / "sticky", 0o1777)
        names.insert(2, "sticky")
        # The kinds that only POSIX has: a FIFO, a Unix socket (bound by its relative name, as the full path can pass
        # the 104-byte limit of macOS) and the null device through a link.
        os.mkfifo(root / "fifo")
        here = os.getcwd()
        os.chdir(root)
        try:
            with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as unix:
                unix.bind("socket")
        finally:
            os.chdir(here)
        symlink("/dev/null", root / "null")
        names += ["fifo", "socket", "null"]
    lines = run_program(root, work, LSTAT_PROGRAM, "lstat", root, *names)

    def expected(label, name, info):
        if info is None:
            return "%s error" % label
        kind = ftype(info.st_mode)
        # The size of a link is the length of its text (Python's lstat says 0 for it on Windows).
        size = 0 if kind == "directory" else len(os.fsencode(os.readlink(root / name))) if kind == "link" else info.st_size
        return "%s %s %d %d %d %d %d" % (label, kind, size, stat.S_IMODE(info.st_mode), info.st_uid, info.st_gid,
                                        info.st_mtime_ns // 10**9)

    def seen(call, name):
        try:
            return call(root / name)
        except OSError:
            return None

    def shown(line):
        # "lstat name kind size mode uid gid time": the mode, the owner and the group go on Windows.
        # A write to the null device may move its time, so its time is not compared.
        words = line.split()
        if words[:2] == ["stat", "null"]:
            words = words[:-1]
        return " ".join(words[:4] + words[7:]) if WINDOWS and len(words) > 3 else " ".join(words)

    want = []
    for name in names:
        want.append(expected("lstat " + name, name, seen(os.lstat, name)))
        want.append(expected("stat " + name, name, seen(os.stat, name)))
    assert [shown(line) for line in lines] == [shown(line) for line in want]
    # The spot checks the TMPDIR check and the sweep depend on: a link is itself (its size is the length of its text),
    # the sticky bit is in the mode.
    by_label = {" ".join(line.split()[:2]): line for line in lines}
    assert by_label["lstat file"].split()[2:4] == ["file", "5"]
    assert by_label["lstat link-file"].split()[2:4] == ["link", "4"]
    assert by_label["stat link-file"].split()[2:4] == ["file", "5"]
    assert by_label["lstat link-dir"].split()[2:4] == ["link", "3"]
    assert by_label["stat link-dir"].split()[2:4] == ["directory", "0"]
    assert by_label["lstat dangling"].split()[2:4] == ["link", "7"]
    assert [by_label[label] for label in ("stat dangling", "lstat missing", "stat missing")] == [
        "stat dangling error", "lstat missing error", "stat missing error"]
    if not WINDOWS:
        assert by_label["lstat file"].startswith("lstat file file 5 416 ")
        assert by_label["lstat sticky"].startswith("lstat sticky directory 0 1023 ")
        assert [by_label[label].split()[2] for label in ("stat fifo", "stat socket", "lstat null", "stat null")] == [
            "fifo", "socket", "link", "characterSpecial"]

def test_try_lock_on_two_handles_of_one_file_is_released_by_close(root, work):
    lines = run_program(root, work, LOCK_PROGRAM, "lock", root / "lock")
    assert lines == ["ok(true)", "ok(true)", "ok(false)", "true", "ok(true)", "false", "false"]
    if not WINDOWS:
        assert stat.S_IMODE((root / "lock").stat().st_mode) == 0o600

def test_try_lock_takes_an_append_handle_of_an_existing_file(root, work):
    path = root / "app.lock"
    path.write_text("head ")
    lines = run_program(root, work, APPEND_LOCK_PROGRAM, "append-lock", path)
    assert lines == ["ok(true)", "ok(false)", "true", "true", "ok(true)"]
    assert path.read_text() == "head tail"

def test_try_lock_contends_across_processes_and_dies_with_its_holder(root, work, adopt):
    path = root / "lock"
    path.write_text("")
    bytecode = compile_work_text(work, CONTENTION_PROGRAM, "contention")

    def probe():
        result = run_vm(bytecode, args=[str(path), "probe"], env=vm_environment(), cwd=root)
        assert (result.code, result.stderr) == (0, "")
        return result.stdout.strip()

    assert probe() == "true"
    # The holder never closes the file: ending the process releases the lock.
    holder = adopt(start_vm(bytecode, str(path), "hold", stdin=True, cwd=root))
    assert holder.next_line() == "true"
    assert probe() == "false"
    holder.close_stdin()
    assert holder.wait() == 0
    assert probe() == "true"
    # A killed holder releases it too.
    killed = adopt(start_vm(bytecode, str(path), "hold", stdin=True, cwd=root))
    assert killed.next_line() == "true"
    assert probe() == "false"
    if WINDOWS:
        killed.process.kill()
    else:
        os.killpg(killed.process.pid, signal.SIGKILL)
    killed.wait()
    assert probe() == "true"

def test_a_child_does_not_keep_the_lock_after_the_handle_closes(root, work, adopt):
    path = root / "lock"
    path.write_text("")
    bytecode = compile_work_text(work, CONTENTION_PROGRAM, "contention")
    holder = adopt(start_vm(bytecode, str(path), "spawn", stdin=True, cwd=root))
    assert holder.next_line() == "true"
    assert holder.next_line() == "closed"
    # The `sleep` child is alive and was started after the lock was taken, yet the lock is free.
    result = run_vm(bytecode, args=[str(path), "probe"], env=vm_environment(), cwd=root)
    assert result.stdout.strip() == "true"
    holder.close_stdin()
    assert holder.wait() == 0

@host_only(WINDOWS, "a FIFO cannot be locked; Windows has no FIFO files (test_opening_a_device_fails_before_any_lock in test_windows_metadata_and_locks.py checks a device)")
def test_try_lock_refuses_what_is_not_a_regular_file(root, work):
    os.mkfifo(root / "fifo")
    lines = run_program(root, work, DEVICE_LOCK_PROGRAM, "devicelock", root)
    assert lines == ['error("filesystem: only a regular file can be locked", kind: "io.failed")'] * 2

def test_make_directory_error_names_the_path_and_os_reason(root, work):
    text = """\
def main() -> Void
  base = System.args()[0]
  IO.inspect(Dir.mkdir_private(base + "/missing/x", 5000))
end
"""
    lines = run_program(root, work, text, "make-directory-error", root.as_posix())
    assert lines == [
        'error("filesystem: cannot make directory\\n  path: %s/missing/x\\n  system error: '
        'No such file or directory; errno=2", kind: "io.not_found", code: 2, details: {"path": "%s/missing/x"})'
        % (root.as_posix(), root.as_posix())]
    assert not (root / "missing").exists()

def test_children_never_get_the_metrics_variables_but_the_program_reads_them(root, work):
    extra = {"AGENTICA_VM_METRICS": "9465", "AGENTICA_VM_METRICS_FILE": "/nowhere/metrics.prom",
             "AGENTICA_VM_METRICS_KEPT": "kept", "OTHER_VARIABLE": "stays"}
    lines = run_program(root, work, ENV_PROGRAM, "env", env=extra)
    assert lines[0] == "own 9465 /nowhere/metrics.prom"
    # Only the exact names go; a longer name that starts with them is an ordinary variable.
    assert sorted(lines[1:]) == ["AGENTICA_VM_METRICS_KEPT=kept", "OTHER_VARIABLE=stays"]

def test_executable_is_the_path_of_the_running_binary(root, work):
    program = "def main() -> Void\n  puts(System.executable())\nend\n"
    (path,) = run_program(root, work, program, "executable", flags=("--sandbox",))
    assert os.path.isabs(path)
    assert os.path.realpath(path) == os.path.realpath(vm_binary())



def test_hostname_is_the_name_the_system_holds_and_stays_on_under_deny_env(root, work):
    program = "def main() -> Void\n  puts(System.hostname().unwrap!)\nend\n"
    assert run_program(root, work, program, "hostname", flags=("--deny-env",)) == [socket.gethostname()]
