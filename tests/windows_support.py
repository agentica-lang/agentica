"""Shared low-level helpers for Windows filesystem tests."""

from __future__ import annotations

import csv
import ctypes
import os
import subprocess
import uuid
from collections.abc import Callable
from contextlib import contextmanager
from pathlib import Path
from typing import Any

from tests.agentica_test import Result, TestCase, run_vm, start_vm, vm_environment


def long_paths_enabled() -> bool:
    """True when Windows lifts the MAX_PATH limit for a program that declares longPathAware in its manifest, as
    agentica.exe does: the LongPathsEnabled value of the registry is 1. False with no registry (Wine runs Python on
    Linux)."""
    try:
        import winreg
        with winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE, r"SYSTEM\CurrentControlSet\Control\FileSystem") as key:
            return winreg.QueryValueEx(key, "LongPathsEnabled")[0] == 1
    except (ImportError, OSError):
        return False


def application_manifest(path: str | Path) -> str:
    """The application manifest in the resources of an executable file (RT_MANIFEST, resource 1), as the Windows loader
    reads it."""
    from ctypes import wintypes
    kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
    kernel32.LoadLibraryExW.argtypes = [wintypes.LPCWSTR, wintypes.HANDLE, wintypes.DWORD]
    kernel32.LoadLibraryExW.restype = wintypes.HMODULE
    kernel32.FindResourceW.argtypes = [wintypes.HMODULE, ctypes.c_void_p, ctypes.c_void_p]
    kernel32.FindResourceW.restype = ctypes.c_void_p
    kernel32.SizeofResource.argtypes = [wintypes.HMODULE, ctypes.c_void_p]
    kernel32.SizeofResource.restype = wintypes.DWORD
    kernel32.LoadResource.argtypes = [wintypes.HMODULE, ctypes.c_void_p]
    kernel32.LoadResource.restype = ctypes.c_void_p
    kernel32.LockResource.argtypes = [ctypes.c_void_p]
    kernel32.LockResource.restype = ctypes.c_void_p
    kernel32.FreeLibrary.argtypes = [wintypes.HMODULE]
    load_library_as_datafile, rt_manifest = 0x2, 24
    module = kernel32.LoadLibraryExW(str(path), None, load_library_as_datafile)
    assert module, ctypes.WinError(ctypes.get_last_error())
    try:
        found = kernel32.FindResourceW(module, 1, rt_manifest)
        assert found, ctypes.WinError(ctypes.get_last_error())
        size = kernel32.SizeofResource(module, found)
        return ctypes.string_at(kernel32.LockResource(kernel32.LoadResource(module, found)), size).decode("utf-8")
    finally:
        kernel32.FreeLibrary(module)


def kernel32_file_api() -> Any:
    """Return kernel32 with correctly typed CreateFileW and CloseHandle calls."""
    kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
    kernel32.CreateFileW.argtypes = [
        ctypes.c_wchar_p,
        ctypes.c_uint32,
        ctypes.c_uint32,
        ctypes.c_void_p,
        ctypes.c_uint32,
        ctypes.c_uint32,
        ctypes.c_void_p,
    ]
    kernel32.CreateFileW.restype = ctypes.c_void_p
    kernel32.CloseHandle.argtypes = [ctypes.c_void_p]
    kernel32.CloseHandle.restype = ctypes.c_int
    return kernel32


def assert_rename_race(
    test_case: TestCase,
    bytecode: str | Path,
    root: Path,
    source_name: Callable[[int], str],
) -> None:
    """Assert concurrent renames have one winner and preserve each losing source."""
    target = root / "target"
    sources = []
    for number in range(6):
        source = root / source_name(number)
        source.write_text(str(number))
        sources.append(source)
    racers = [test_case.adopt(start_vm(bytecode, str(source), str(target), cwd=root)) for source in sources]
    answers = [racer.next_line() for racer in racers]
    for racer in racers:
        test_case.assertEqual(racer.wait(), 0)
    test_case.assertEqual(sorted(answers), ["false"] * 5 + ["true"])
    winner = answers.index("true")
    test_case.assertEqual(target.read_text(), str(winner))
    test_case.assertFalse(sources[winner].exists())
    for number, source in enumerate(sources):
        test_case.assertEqual(source.exists(), number != winner)


def run_vm_with_stdout(
    test_case: TestCase,
    bytecode: str | Path,
    arguments: list[str],
    root: Path,
    expected_stdout: str,
) -> Result:
    """Run one VM program in `root` and assert its successful stdout."""
    result = run_vm(bytecode, args=arguments, env=vm_environment(), cwd=root)
    test_case.assertEqual((result.code, result.stdout), (0, expected_stdout))
    return result


PROCESS_QUERY_LIMITED_INFORMATION = 0x1000

# Makes the file at args[1] with create_private, which gives it the access list only the owner has, and copies args[0].
COPY_PROGRAM = """\
def main() -> Void
  args = System.args()
  input = Result.unwrap!(File.open(args[0], "read", 5000))
  out = Result.unwrap!(File.open(args[1], "create_private", 5000))
  bytes = Result.unwrap!(File.read_bytes(input, 1048576, 5000))
  Result.unwrap!(File.write_bytes(out, bytes, 5000))
  Result.unwrap!(File.close(input, 5000))
  Result.unwrap!(File.close(out, 5000))
end
"""


def process_handle_count(pid: int) -> int:
    """The number of kernel handles that the process `pid` holds open (GetProcessHandleCount), the Windows counterpart
    of counting the entries of /proc/self/fd."""
    kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
    kernel32.OpenProcess.argtypes = [ctypes.c_uint32, ctypes.c_int, ctypes.c_uint32]
    kernel32.OpenProcess.restype = ctypes.c_void_p
    kernel32.GetProcessHandleCount.argtypes = [ctypes.c_void_p, ctypes.POINTER(ctypes.c_uint32)]
    kernel32.GetProcessHandleCount.restype = ctypes.c_int
    kernel32.CloseHandle.argtypes = [ctypes.c_void_p]
    kernel32.CloseHandle.restype = ctypes.c_int
    process = kernel32.OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, 0, pid)
    if not process:
        raise ctypes.WinError(ctypes.get_last_error())
    try:
        count = ctypes.c_uint32()
        if not kernel32.GetProcessHandleCount(process, ctypes.byref(count)):
            raise ctypes.WinError(ctypes.get_last_error())
        return count.value
    finally:
        kernel32.CloseHandle(process)


ERROR_NO_DATA = 232
ERROR_PIPE_CONNECTED = 535
ERROR_PIPE_LISTENING = 536
PIPE_ACCESS_DUPLEX = 3
PIPE_NOWAIT = 1
PIPE_ROOT = "\\\\.\\pipe\\"


class NamedPipeServer:
    r"""A named pipe that the test makes, with a few instances, for a program that tries to open it by a path.

    Windows has no FIFO file: a pipe is a server handle that a peer makes, and a client opens it by a name below
    \\.\pipe\. Each instance is in no-wait mode, so clients() can ask at any time, without blocking, which instances
    a client came to and whether it still holds them. A call that first stats the path takes one instance for the
    stat, so the pipe has more instances than one, and the open that follows can reach the instance of its own.
    Use it as a context manager; the name is unique to the test.
    """

    def __init__(self, instances: int = 4) -> None:
        self.name = "agentica-test-%d-%s" % (os.getpid(), uuid.uuid4().hex)
        self._kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
        self._kernel32.CreateNamedPipeW.argtypes = [ctypes.c_wchar_p] + [ctypes.c_uint32] * 6 + [ctypes.c_void_p]
        self._kernel32.CreateNamedPipeW.restype = ctypes.c_void_p
        self._kernel32.ConnectNamedPipe.argtypes = [ctypes.c_void_p, ctypes.c_void_p]
        self._kernel32.ConnectNamedPipe.restype = ctypes.c_int
        self._kernel32.CloseHandle.argtypes = [ctypes.c_void_p]
        self._kernel32.CloseHandle.restype = ctypes.c_int
        self._handles: list[int] = []
        try:
            for _ in range(instances):
                handle = self._kernel32.CreateNamedPipeW(self.path(), PIPE_ACCESS_DUPLEX, PIPE_NOWAIT, instances,
                                                         65536, 65536, 0, None)
                if handle is None or handle == ctypes.c_void_p(-1).value:
                    raise ctypes.WinError(ctypes.get_last_error())
                self._handles.append(handle)
        except OSError:
            self.close()
            raise

    def path(self, root: str = PIPE_ROOT) -> str:
        r"""The name of the pipe below `root`, a spelling of the pipe folder (\\localhost\pipe\ is another)."""
        return root + self.name

    def clients(self) -> list[str]:
        """For each instance: "waiting" (no client came), "connected" (a client holds it) or "gone" (one came and left)."""
        states = {ERROR_PIPE_LISTENING: "waiting", ERROR_PIPE_CONNECTED: "connected", ERROR_NO_DATA: "gone"}
        found = []
        for handle in self._handles:
            if self._kernel32.ConnectNamedPipe(handle, None):
                found.append("connected")
                continue
            error = ctypes.get_last_error()
            if error not in states:
                raise ctypes.WinError(error)
            found.append(states[error])
        return found

    def close(self) -> None:
        while self._handles:
            self._kernel32.CloseHandle(self._handles.pop())

    def __enter__(self) -> "NamedPipeServer":
        return self

    def __exit__(self, *problem: object) -> None:
        self.close()


def current_user_sid() -> str:
    """The security identifier of the user that runs the tests, as `S-1-5-21-...`."""
    identity = subprocess.run(["whoami.exe", "/user", "/fo", "csv", "/nh"], capture_output=True, text=True,
                              errors="replace", check=False, timeout=60)
    assert identity.returncode == 0, identity.stderr
    sid = next(csv.reader(identity.stdout.splitlines()))[1]
    assert sid.startswith("S-1-"), sid
    return sid


def icacls(path: str | Path, *arguments: str) -> None:
    """Change the access list of `path` with icacls.exe; the call must succeed."""
    changed = subprocess.run(["icacls.exe", str(path), *arguments], capture_output=True, text=True,
                             errors="replace", check=False, timeout=60)
    assert changed.returncode == 0, changed.stdout + changed.stderr


@contextmanager
def access_denied(path: str | Path, rights: str):
    """Deny `rights` (icacls letters such as `RD` or `WD,AD`) on `path` to the current user and to Everyone, and remove
    the denials on exit. The runner's backup and restore privileges bypass the list: run the code that must be refused
    inside `without_backup_restore_privileges()` too."""
    who = ["*" + current_user_sid(), "*S-1-1-0"]
    try:
        for name in who:
            icacls(path, "/deny", "%s:(%s)" % (name, rights))
        yield
    finally:
        for name in who:
            icacls(path, "/remove:d", name)


def process_commands(timeout: float = 60) -> list[tuple[int, str, str]]:
    """The id, a "parent PARENT, started DATE" note and the command line of every process (Win32_Process)."""
    system = Path(os.environ["SystemRoot"]) / "System32"
    listing = subprocess.run(
        [str(system / "WindowsPowerShell" / "v1.0" / "powershell.exe"), "-NoProfile", "-NonInteractive", "-Command",
         "[Console]::OutputEncoding = [Text.Encoding]::UTF8; "
         "Get-CimInstance Win32_Process | ForEach-Object { '{0}|{1}|{2:o}|{3}' -f "
         "$_.ProcessId, $_.ParentProcessId, $_.CreationDate, $_.CommandLine }"],
        capture_output=True, check=False, timeout=timeout)
    assert listing.returncode == 0, listing.stderr.decode(errors="replace")
    commands = []
    for line in listing.stdout.decode("utf-8", errors="replace").splitlines():
        number, parent, started, command = (line.split("|", 3) + ["", "", ""])[:4]
        if number.strip().isdigit():
            commands.append((int(number), "parent %s, started %s" % (parent, started), command))
    return commands


def plain_command(value: str) -> str:
    """A command line or a path compared without regard to case or the direction of the slashes."""
    return value.lower().replace("/", "\\")


def processes_mentioning(text: str | Path) -> list[int]:
    """The ids of the processes whose command line contains `text` (without regard to case or the direction of the
    slashes), the Windows counterpart of reading /proc/<pid>/cmdline."""
    needle = plain_command(str(text))
    return [number for number, _, command in process_commands() if needle in plain_command(command)]


def processes_naming(texts: list[str], timeout: float) -> str:
    """The processes whose command line names one of `texts`, one "pid (parent, start) command" line each."""
    needles = [plain_command(text) for text in texts]
    return "\n".join("%d (%s) %s" % (number, note, command) for number, note, command in process_commands(timeout)
                     if any(needle in plain_command(command) for needle in needles))


@contextmanager
def without_backup_restore_privileges():
    """Prevent the runner's restore privilege from bypassing ACLs in children."""
    from ctypes import wintypes

    class Luid(ctypes.Structure):
        _fields_ = [("low", wintypes.DWORD), ("high", wintypes.LONG)]

    class Privileges(ctypes.Structure):
        _fields_ = [("count", wintypes.DWORD), ("luid", Luid), ("attributes", wintypes.DWORD)]

    kernel32 = kernel32_file_api()
    kernel32.GetCurrentProcess.restype = wintypes.HANDLE
    advapi32 = ctypes.WinDLL("advapi32", use_last_error=True)
    advapi32.OpenProcessToken.argtypes = [wintypes.HANDLE, wintypes.DWORD, ctypes.POINTER(wintypes.HANDLE)]
    advapi32.LookupPrivilegeValueW.argtypes = [wintypes.LPCWSTR, wintypes.LPCWSTR, ctypes.POINTER(Luid)]
    advapi32.AdjustTokenPrivileges.argtypes = [
        wintypes.HANDLE, wintypes.BOOL, ctypes.POINTER(Privileges), wintypes.DWORD,
        ctypes.POINTER(Privileges), ctypes.POINTER(wintypes.DWORD),
    ]
    token = wintypes.HANDLE()
    assert advapi32.OpenProcessToken(kernel32.GetCurrentProcess(), 0x28, ctypes.byref(token))
    previous = []
    try:
        for name in ("SeBackupPrivilege", "SeRestorePrivilege"):
            requested = Privileges(count=1)
            assert advapi32.LookupPrivilegeValueW(None, name, ctypes.byref(requested.luid))
            old = Privileges()
            size = wintypes.DWORD()
            assert advapi32.AdjustTokenPrivileges(
                token, False, ctypes.byref(requested), ctypes.sizeof(old),
                ctypes.byref(old), ctypes.byref(size),
            )
            previous.append(old)
        yield
    finally:
        for old in reversed(previous):
            assert advapi32.AdjustTokenPrivileges(token, False, ctypes.byref(old), 0, None, None)
        kernel32.CloseHandle(token)
