"""The gc_survival trace over the benchmark programs, the front end and an HTTP server (phase F0 of #1695).

Each run has one scheduler and AGENTICA_VM_TRACE=gc_survival: of the objects under 4 KiB that the turns allocate, the
share still live after each window of about --window bytes is what a per-task nursery would promote. A benchmark is
compiled first and run from its bytecode, so its row is the program's alone; `self-check` and `self-compile` are the
front end checking and compiling itself; `http-server` is examples/http_server.agc serving --requests GET requests
over keep-alive connections from this script. The table is markdown; --sites names the allocation sites that kept
the most bytes. Naming a site needs the symbols of the binary (the local build keeps them), nm, addr2line and objdump;
without them the "without frames" column is "-" and --sites stops with a message.
"""
import argparse
import functools
import http.client
import os
import re
import signal
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "benchmarks"))
from run import EXE, FRONT_END, NAMES, PROGRAMS  # noqa: E402

FIELDS = re.compile(r"(\w+)=(\S+)")


def records(folder):
    """The survival lines of every trace file: the totals of each runtime, with the sites after it."""
    runs = []
    for path in sorted(folder.iterdir()):
        for line in path.read_text(encoding="utf-8").splitlines():
            if " survival " in line:
                runs.append({"fields": dict(FIELDS.findall(line)), "sites": []})
            elif " survival_site " in line and runs:
                runs[-1]["sites"].append(dict(FIELDS.findall(line)))
    return runs


def environment(folder, window, sample):
    return {**os.environ, "AGENTICA_SCHEDULERS": "1", "AGENTICA_VM_TRACE": "gc_survival",
            "AGENTICA_VM_TRACE_FILE": str(Path(folder) / "{pid}.trace"), "AGENTICA_GC_SURVIVAL_WINDOW": window,
            "AGENTICA_GC_SURVIVAL_SAMPLE": str(sample)}


def traced(words, window, sample, cwd):
    with tempfile.TemporaryDirectory(prefix="agc-survival-") as folder:
        done = subprocess.run([str(EXE), *words], cwd=cwd, env=environment(folder, window, sample),
                              stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True)
        if done.returncode != 0:
            sys.exit("%s failed (%d): %s" % (" ".join(words), done.returncode, done.stderr[-2000:]))
        return records(Path(folder))


def served(program, requests, window, sample):
    """The server's runs after REQUESTS requests, 1000 per keep-alive connection, and a SIGTERM."""
    with tempfile.TemporaryDirectory(prefix="agc-survival-") as folder:
        server = subprocess.Popen([str(EXE), "run", "--", str(program), "serve"],
                                  env=environment(folder, window, sample), stdout=subprocess.PIPE, text=True)
        try:
            port = int(server.stdout.readline())
            for first in range(0, requests, 1000):
                connection = http.client.HTTPConnection("127.0.0.1", port, timeout=30)
                for _ in range(first, min(first + 1000, requests)):
                    connection.request("GET", "/")
                    answer = connection.getresponse()
                    if answer.status != 200 or answer.read() != b"hello\n":
                        sys.exit("http-server: a wrong answer")
                connection.close()
            server.send_signal(signal.SIGTERM)
            server.wait(timeout=60)
        finally:
            if server.poll() is None:
                server.kill()
                server.wait()
        return records(Path(folder))


# The sites of task frames, registers, native call state and list builders, which the plan of #1695 keeps out of the
# nursery: the "without frames" column leaves them out of both the kept and the allocated bytes. A site is the return
# address of a call, named "caller > callee": agc_alloc is inlined into the allocators of value.c (agc_new_struct and
# others), so a struct that plain_turn makes is "plain_turn > agc_new_struct", and only plain_turn's own calls of
# agc_alloc are frames.
FRAME_CALLERS = {"plain_turn", "jit_turn", "ensure_registers", "new_frame", "start_native", "builder_begin"}
ALLOCATORS = {"agc_alloc", "agc_alloc_atomic"}


def total(runs):
    keys = ("windows", "dropped", "objects", "bytes", "kept_objects", "kept_bytes", "atomic_kept_bytes")
    sums = {key: 0 for key in keys}
    for run in runs:
        for key in sums:
            sums[key] += int(run["fields"][key])
    return sums


def share(part, whole):
    return "%.1f%%" % (100.0 * part / whole) if whole else "-"


def symbols():
    """The function symbols of the binary, as a sorted list of (address, name)."""
    nm = subprocess.run(["nm", "-n", str(EXE)], capture_output=True, text=True, check=True).stdout
    return [(int(f[0], 16), f[2]) for f in (line.split() for line in nm.splitlines()) if len(f) == 3 and f[1] in "Tt"]


@functools.cache
def binary():
    """(symbols, .text section) of the binary, or None when they cannot name a site: no out-of-line agc_alloc symbol
    (a stripped binary), no ELF .text section (macOS, Windows) or a missing tool."""
    try:
        table = symbols()
        if not any(name == "agc_alloc" for _, name in table):
            return None
        return table, text_section()
    except (OSError, subprocess.CalledProcessError, StopIteration):
        return None


# Whether any site's callee was read; when none was (not x86-64, or calls through a PLT), the frame sites cannot be
# told apart and the "without frames" column is the kept share.
CALLEES_READ = []


def by_site(runs, table):
    """{return address in the binary, or None for the sites past the table: [kept bytes, small bytes]} over RUNS."""
    alloc = next(address for address, name in table if name == "agc_alloc")
    rows = {}
    for run in runs:
        base = int(run["fields"]["base"], 16)
        for site in run["sites"]:
            address = int(site["site"], 16)
            row = rows.setdefault(address - base + alloc if address else None, [0, 0])
            row[0] += int(site["kept_bytes"])
            row[1] += int(site["bytes"])
    return rows


def callee(address, table, text):
    """The function that the call ending at ADDRESS calls: a 5-byte `call rel32` on x86-64, else "?"."""
    start, offset, data = text
    at = address - 5 - start + offset
    if not 0 <= at - offset < len(data) - 5 or data[at - offset] != 0xE8:
        return "?"
    target = address + int.from_bytes(data[at - offset + 1:at - offset + 5], "little", signed=True)
    name = next((name for start_at, name in table if start_at == target), "?")
    if name != "?":
        CALLEES_READ.append(name)
    return name


def text_section():
    """(address, file offset, bytes) of the binary's .text section."""
    lines = subprocess.run(["objdump", "-h", str(EXE)], capture_output=True, text=True, check=True).stdout.splitlines()
    fields = next(line.split() for line in lines if line.split()[1:2] == [".text"])
    size, address, offset = int(fields[2], 16), int(fields[3], 16), int(fields[5], 16)
    with open(EXE, "rb") as binary:
        binary.seek(offset)
        return address, offset, binary.read(size)


def functions(keys, table, text):
    """{key: "caller > callee"} for the addresses among KEYS."""
    addresses = [key for key in keys if key is not None]
    if not addresses:
        return {}
    named = subprocess.run(["addr2line", "-f", "-s", "-e", str(EXE), *("%x" % (key - 1) for key in addresses)],
                           capture_output=True, text=True, check=True).stdout.splitlines()
    return {key: "%s > %s" % (named[2 * k], callee(key, table, text)) for k, key in enumerate(addresses)}


def is_frame(name):
    caller, _, called = name.partition(" > ")
    return caller in FRAME_CALLERS and called in ALLOCATORS


def without_frames(runs, t):
    """The kept share once the frame and builder sites among each run's top sites are left out; "-" without symbols."""
    if binary() is None:
        return "-"
    table, text = binary()
    rows = by_site(runs, table)
    names = functions(rows, table, text)
    frames = [row for key, row in rows.items() if key in names and is_frame(names[key])]
    return share(t["kept_bytes"] - sum(row[0] for row in frames), t["bytes"] - sum(row[1] for row in frames))


def site_names(runs, count):
    """The calls that kept the most bytes, summed over RUNS."""
    if binary() is None:
        sys.exit("--sites needs the symbol agc_alloc, an ELF .text section, nm, addr2line and objdump: %s is "
                 "stripped or not ELF, or a tool is missing" % EXE)
    table, text = binary()
    top = sorted(by_site(runs, table).items(), key=lambda item: -item[1][0])[:count]
    names = functions((key for key, _ in top), table, text)
    return [(names.get(key, "other sites"), row) for key, row in top]


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--window", default="1M", help="AGENTICA_GC_SURVIVAL_WINDOW (default 1M)")
    parser.add_argument("--sample", type=int, default=1, help="measure one window in N for the benchmarks")
    parser.add_argument("--front-sample", type=int, default=16, help="the same for self-check and self-compile")
    parser.add_argument("--only", nargs="*", help="these benchmarks (default all); self-check, self-compile too")
    parser.add_argument("--sites", type=int, default=0, help="name the N sites that kept the most bytes")
    parser.add_argument("--requests", type=int, default=20000, help="the requests of the http-server run")
    args = parser.parse_args()
    names = args.only if args.only is not None else [*NAMES, "self-check", "self-compile", "http-server"]
    print("| program | small bytes | windows | dropped | kept bytes | without frames | kept objects | atomic of kept |")
    print("|---|---:|---:|---:|---:|---:|---:|---:|")
    every = []
    with tempfile.TemporaryDirectory(prefix="agc-survival-build-") as build:
        for name in names:
            if name == "self-check":
                runs = traced(["--no-cache", "check", str(FRONT_END)], args.window, args.front_sample, ROOT)
            elif name == "self-compile":
                out = Path(build) / "front_end.agcb"
                runs = traced(["--no-cache", "compile", str(FRONT_END), "-o", str(out)], args.window,
                              args.front_sample, ROOT)
            elif name == "http-server":
                program = Path(build) / "http_server.agcb"
                subprocess.run([str(EXE), "compile", str(ROOT / "examples" / "http_server.agc"), "-o", str(program)],
                               check=True)
                runs = served(program, args.requests, args.window, args.sample)
            else:
                program = Path(build) / (name + ".agcb")
                subprocess.run([str(EXE), "compile", str(PROGRAMS / (name + ".agc")), "-o", str(program)], check=True)
                runs = traced(["run", "--", str(program)], args.window, args.sample, ROOT)
            every.extend(runs)
            t = total(runs)
            print("| %s | %d | %d | %d | %s | %s | %s | %s |" % (
                name, t["bytes"], t["windows"], t["dropped"], share(t["kept_bytes"], t["bytes"]),
                without_frames(runs, t), share(t["kept_objects"], t["objects"]),
                share(t["atomic_kept_bytes"], t["kept_bytes"])), flush=True)
    if args.sites:
        print("\n| site | kept bytes | small bytes |\n|---|---:|---:|")
        for name, (kept, small) in site_names(every, args.sites):
            print("| %s | %d | %d |" % (name, kept, small))
    if binary() is None:
        print("\nThe binary has no symbols to name the sites with, so the \"without frames\" column is empty.")
    elif not CALLEES_READ:
        print("\nNo callee of a site could be read (not x86-64, or calls through a PLT), so the \"without frames\" "
              "column is the kept share.")


if __name__ == "__main__":
    main()
