#!/usr/bin/env python3
"""Run a command and, if it is still running after AFTER seconds, print where its process tree waits (a hung step).

    step_watch.py [--after SECONDS] -- COMMAND [ARG...]

The command's output goes straight through and its exit status is the script's (128 + N when a signal N ended it). The
command runs in its own session, so SIGINT and SIGTERM sent to this script reach all of its processes. The dump goes to
standard error once, from a thread, and the script keeps waiting: it ends when the command does, even if `ps` or a
/proc file is stuck on a task of the kernel, and the step's `timeout-minutes` still ends a hang. The dump has the
processes of the command (children, reparented ones of its session or group) and, for every thread, its kernel wait
(`wchan`, `syscall`, and the kernel `stack` through `sudo -n` unless STEP_WATCH_SUDO=0).
"""
import argparse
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
    children, rows = {}, []
    for line in run_ps("-e", "-o", "pid=,ppid=,pgid=,sid=").splitlines():
        pid, ppid, pgid, sid = (int(word) for word in line.split())
        rows.append((pid, pgid, sid))
        children.setdefault(ppid, []).append(pid)
    found, queue = set(), [root_pid]
    while queue:
        pid = queue.pop()
        found.add(pid)
        queue.extend(children.get(pid, []))
    for pid, pgid, sid in rows:
        if root_pid in (pgid, sid):
            found.add(pid)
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


def dump(root_pid, after, done):
    print(f"step_watch: still running after {after} s; the process tree of pid {root_pid}:", file=sys.stderr)
    if not Path("/proc").is_dir():
        print("step_watch: no /proc here, no dump", file=sys.stderr)
        return
    try:
        pids = command_processes(root_pid)
        print(run_ps("-ww", "-o", PS_COLUMNS, "-p", ",".join(map(str, pids))), end="", file=sys.stderr)
        for pid in pids:
            tids = sorted(os.listdir(f"/proc/{pid}/task")) if Path(f"/proc/{pid}/task").is_dir() else []
            for tid in tids:
                if done.is_set():
                    print("step_watch: the command ended, the dump stops", file=sys.stderr)
                    return
                base = f"/proc/{pid}/task/{tid}"
                print(f"step_watch: pid {pid} tid {tid} wchan: {read_proc(base + '/wchan')} syscall: "
                      f"{read_proc(base + '/syscall')}", file=sys.stderr)
            stacks = read_stacks([f"/proc/{pid}/task/{tid}/stack" for tid in tids])
            print(f"step_watch: pid {pid} kernel stacks:\n{stacks}", file=sys.stderr)
    except (OSError, subprocess.SubprocessError, ValueError) as error:
        print(f"step_watch: the dump failed: {error}", file=sys.stderr)
    sys.stderr.flush()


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
        if child is None:
            os._exit(128 + number)
        try:
            os.killpg(child.pid, number)
        except (AttributeError, OSError):
            child.send_signal(number)

    for name in (signal.SIGINT, signal.SIGTERM):
        signal.signal(name, forward)
    try:
        child = subprocess.Popen(command, start_new_session=True)
    except OSError as error:
        print(f"step_watch: {command[0]}: {error.strerror}", file=sys.stderr)
        return 127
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
