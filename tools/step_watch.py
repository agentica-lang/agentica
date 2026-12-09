#!/usr/bin/env python3
"""Run a command and, if it is still running after AFTER seconds, print where its process tree waits (a hung step).

    step_watch.py [--after SECONDS] -- COMMAND [ARG...]

The command's output goes straight through and its exit status is the script's (128 + N when a signal N ended it). The
command stays in this script's process group, so a signal to the group reaches it directly; SIGINT and SIGTERM sent to
this script alone are forwarded, and on Linux the command dies with the script (PR_SET_PDEATHSIG). The dump goes to
standard error once, from a thread, and ends with a `step_watch: end of the dump` line; the script keeps waiting: it
ends when the command does, even if `ps` or a /proc file is stuck on a task of the kernel, and the step's
`timeout-minutes` still ends a hang. The dump has the processes of the command (its children, grandchildren, ...) and,
for every thread, its kernel wait (`wchan`, `syscall`, and the kernel `stack` through `sudo -n` unless
STEP_WATCH_SUDO=0).
"""
import argparse
import ctypes
import os
import signal
import subprocess
import sys
import threading
from pathlib import Path

PS_COLUMNS = "pid,ppid,stat,etime,wchan:20,cmd"
READ_TIMEOUT = 10


def run_ps(*args):
    return subprocess.run(["ps", *args], capture_output=True, text=True, timeout=READ_TIMEOUT,
                          stdin=subprocess.DEVNULL, check=True).stdout


def command_processes(root_pid):
    children = {}
    for line in run_ps("-e", "-o", "pid=,ppid=").splitlines():
        pid, ppid = (int(word) for word in line.split())
        children.setdefault(ppid, []).append(pid)
    found, queue = [], [root_pid]
    while queue:
        pid = queue.pop()
        found.append(pid)
        queue.extend(children.get(pid, []))
    return sorted(found)


def read_proc(path):
    try:
        return Path(path).read_text(encoding="utf-8", errors="replace").strip() or "(empty)"
    except OSError as error:
        return f"({error.strerror})"


def sudo_stacks(paths):
    """The kernel stacks are root's: the GitHub runners allow sudo without a password, and -n never asks for one."""
    if os.environ.get("STEP_WATCH_SUDO") != "0":
        try:
            done = subprocess.run(["sudo", "-n", "tail", "-n", "+1", *paths], capture_output=True, text=True,
                                  timeout=READ_TIMEOUT, stdin=subprocess.DEVNULL)
            if done.stdout.strip():
                return done.stdout.strip()
        except (OSError, subprocess.SubprocessError):
            pass
    return "(Permission denied)"


def read_stacks(paths):
    texts, denied = [], []
    for path in paths:
        try:
            texts.append(f"{path}\n{Path(path).read_text(encoding='utf-8', errors='replace').strip() or '(empty)'}")
        except PermissionError:
            denied.append(path)
        except OSError as error:
            texts.append(f"{path}\n({error.strerror})")
    return "\n".join(texts + ([sudo_stacks(denied)] if denied else []))


def dump_process(pid, done):
    tids = sorted(os.listdir(f"/proc/{pid}/task"))
    for tid in tids:
        if done.is_set():
            return
        base = f"/proc/{pid}/task/{tid}"
        print(f"step_watch: pid {pid} tid {tid} wchan: {read_proc(base + '/wchan')} syscall: "
              f"{read_proc(base + '/syscall')}", file=sys.stderr)
    print(f"step_watch: pid {pid} kernel stacks:\n{read_stacks([f'/proc/{pid}/task/{tid}/stack' for tid in tids])}",
          file=sys.stderr)


def dump(root_pid, after, done):
    print(f"step_watch: still running after {after} s; the process tree of pid {root_pid}:", file=sys.stderr)
    if not Path("/proc").is_dir():
        print("step_watch: no /proc here, no dump", file=sys.stderr)
        return
    try:
        pids = command_processes(root_pid)
        print(run_ps("-ww", "-o", PS_COLUMNS, "-p", ",".join(map(str, pids))), end="", file=sys.stderr)
    except (OSError, subprocess.SubprocessError, ValueError) as error:
        print(f"step_watch: the process list failed: {error}", file=sys.stderr)
        pids = [root_pid]
    for pid in pids:
        try:
            dump_process(pid, done)
        except (OSError, subprocess.SubprocessError) as error:
            print(f"step_watch: pid {pid}: {error}", file=sys.stderr)
    print("step_watch: end of the dump", file=sys.stderr)
    sys.stderr.flush()


def child_setup_hook(signals):
    """Runs in the child before exec: it must not keep the signals that the parent blocks around Popen, and on Linux
    it dies with the parent."""
    prctl = ctypes.CDLL(None).prctl if sys.platform.startswith("linux") else None
    parent = os.getpid()

    def hook():
        signal.pthread_sigmask(signal.SIG_UNBLOCK, signals)
        if prctl:
            prctl(1, signal.SIGKILL)  # PR_SET_PDEATHSIG
            if os.getppid() != parent:
                os._exit(1)

    return hook


def main(argv):
    parser = argparse.ArgumentParser(usage="step_watch.py [--after SECONDS] -- COMMAND [ARG...]")
    parser.add_argument("--after", type=int, default=300)
    parser.add_argument("command", nargs=argparse.REMAINDER)
    args = parser.parse_args(argv)
    command = args.command[1:] if args.command[:1] == ["--"] else args.command
    if not command:
        parser.error("no command")
    child = None

    def forward(number, frame):
        if child is not None:
            child.send_signal(number)

    signals = (signal.SIGINT, signal.SIGTERM)
    for name in signals:
        signal.signal(name, forward)
    has_mask = hasattr(signal, "pthread_sigmask")
    if has_mask:
        signal.pthread_sigmask(signal.SIG_BLOCK, signals)
    try:
        child = subprocess.Popen(command, preexec_fn=child_setup_hook(signals) if has_mask else None)
    except OSError as error:
        print(f"step_watch: {command[0]}: {error.strerror}", file=sys.stderr)
        return 127
    finally:
        if has_mask:
            signal.pthread_sigmask(signal.SIG_UNBLOCK, signals)
    done = threading.Event()

    def watch():
        if not done.wait(args.after):
            dump(child.pid, args.after, done)

    threading.Thread(target=watch, daemon=True).start()
    code = child.wait()
    done.set()
    return 128 - code if code < 0 else code


if __name__ == "__main__":
    status = main(sys.argv[1:])
    sys.stdout.flush()
    sys.stderr.flush()
    os._exit(status)
