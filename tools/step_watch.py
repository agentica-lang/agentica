#!/usr/bin/env python3
"""Run a command and, if it is still running after AFTER seconds, print where its process tree waits (a hung step).

    step_watch.py [--after SECONDS] -- COMMAND [ARG...]

The command's output goes straight through and its exit status is the script's (128 + N when a signal N ended it). The
dump goes to standard error once and the script keeps waiting: the step's `timeout-minutes` still ends a hang.
"""
import argparse
import signal
import subprocess
import sys
from pathlib import Path

PS_COLUMNS = "pid,ppid,stat,etime,wchan:20,cmd"


def descendants(root_pid):
    table = subprocess.run(["ps", "-e", "-o", "pid=,ppid="], capture_output=True, text=True, check=True).stdout
    children = {}
    for line in table.splitlines():
        pid, ppid = (int(word) for word in line.split())
        children.setdefault(ppid, []).append(pid)
    found, queue = [], [root_pid]
    while queue:
        pid = queue.pop()
        found.append(pid)
        queue.extend(children.get(pid, []))
    return sorted(found)


def read_proc(pid, name):
    try:
        return Path(f"/proc/{pid}/{name}").read_text(encoding="utf-8", errors="replace").strip() or "(empty)"
    except PermissionError:
        return sudo_read(pid, name)
    except OSError as error:
        return f"({error.strerror})"


def sudo_read(pid, name):
    # The kernel stack is root's; the GitHub runners allow sudo without a password, and -n never asks for one.
    try:
        done = subprocess.run(["sudo", "-n", "cat", f"/proc/{pid}/{name}"], capture_output=True, text=True, timeout=10)
    except (OSError, subprocess.SubprocessError):
        return "(Permission denied)"
    return done.stdout.strip() or "(Permission denied)"


def dump(root_pid, after):
    print(f"step_watch: still running after {after} s; the process tree of pid {root_pid}:", file=sys.stderr)
    if not Path("/proc").is_dir():
        print("step_watch: no /proc here, no dump", file=sys.stderr)
        return
    try:
        pids = descendants(root_pid)
        ps = subprocess.run(["ps", "-ww", "-o", PS_COLUMNS, "-p", ",".join(map(str, pids))], capture_output=True, text=True)
        print(ps.stdout + ps.stderr, end="", file=sys.stderr)
        for pid in pids:
            print(f"step_watch: pid {pid} wchan: {read_proc(pid, 'wchan')}", file=sys.stderr)
            print(f"step_watch: pid {pid} stack:\n{read_proc(pid, 'stack')}", file=sys.stderr)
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
    try:
        child = subprocess.Popen(command)
    except OSError as error:
        print(f"step_watch: {command[0]}: {error.strerror}", file=sys.stderr)
        return 127
    for name in (signal.SIGINT, signal.SIGTERM):
        signal.signal(name, lambda number, frame: child.send_signal(number))
    try:
        child.wait(timeout=args.after)
    except subprocess.TimeoutExpired:
        dump(child.pid, args.after)
        child.wait()
    return 128 - child.returncode if child.returncode < 0 else child.returncode


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
