"""Compares the collector of two agentica binaries on benchmarks/gc/parallel-records.agc (#2305).

Each binary compiles the program, then the two run in turns (the order flips every round) at each task count, with
young memory on and off. GC_PRINT_STATS gives the collections and their time; the program prints its records per
second; user+sys is the child's. The table shows the medians. Run it on both builds of a GC pin change (the old pin
and the new one) and paste the table in the PR: a rise in collections is the signal, rates are noisy. It never fails
on the numbers, only when a run fails. POSIX only (libgc writes its log elsewhere on Windows).
"""
import argparse
import os
import re
import resource
import statistics
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
PROGRAM = ROOT / "benchmarks" / "gc" / "parallel-records.agc"
COLLECTION = re.compile(r"^GC #[0-9]+ freed", re.M)
COLLECTION_TIME = re.compile(r"^Complete collection took ([0-9]+) ms ([0-9]+) ns", re.M)
RESULT = re.compile(r"^records=([0-9]+) ms=[0-9]+ records_per_s=([0-9]+) ", re.M)
BUSY_LOAD = 2.0


def compile_program(binary, folder, label):
    bytecode = folder / f"{label}.agcb"
    done = subprocess.run([binary, "compile", str(PROGRAM), "-o", str(bytecode)], capture_output=True, text=True,
                          check=False)
    if done.returncode != 0:
        sys.exit(f"{binary} could not compile {PROGRAM}:\n{done.stderr}")
    return bytecode


def run_once(binary, bytecode, tasks, lines, young):
    env = {**os.environ, "GC_PRINT_STATS": "1"}
    env.pop("AGENTICA_GC_YOUNG", None)
    if young == "off":
        env["AGENTICA_GC_YOUNG"] = "off"
    before = resource.getrusage(resource.RUSAGE_CHILDREN)
    done = subprocess.run([binary, "run", "--", str(bytecode), str(tasks), str(lines)], capture_output=True,
                          text=True, env=env, check=False)
    after = resource.getrusage(resource.RUSAGE_CHILDREN)
    result = RESULT.search(done.stdout)
    if done.returncode != 0 or not result or int(result.group(1)) != lines:
        sys.exit(f"{binary} failed at {tasks} tasks, young {young} (exit {done.returncode}):\n"
                 f"{done.stdout}{done.stderr[-2000:]}")
    gc_ms = sum(int(ms) + int(ns) / 1e6 for ms, ns in COLLECTION_TIME.findall(done.stderr))
    return {
        "collections": len(COLLECTION.findall(done.stderr)),
        "gc_ms": gc_ms,
        "rate": int(result.group(2)),
        "cpu": (after.ru_utime - before.ru_utime) + (after.ru_stime - before.ru_stime),
    }


def median(samples, key):
    return statistics.median(sample[key] for sample in samples)


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--old", required=True, help="the agentica binary built with the old GC pin")
    parser.add_argument("--new", required=True, help="the agentica binary built with the new GC pin")
    parser.add_argument("--runs", type=int, default=5)
    parser.add_argument("--lines", type=int, default=600000)
    parser.add_argument("--tasks", default="1,4,8")
    parser.add_argument("--young", default="on,off")
    args = parser.parse_args()
    if os.name != "posix":
        sys.exit("gc_compare.py reads libgc's log on stderr, which is POSIX only")
    binaries = {"old": os.path.abspath(args.old), "new": os.path.abspath(args.new)}
    load = os.getloadavg()[0]
    rows = []
    with tempfile.TemporaryDirectory() as folder:
        bytecode = {label: compile_program(path, Path(folder), label) for label, path in binaries.items()}
        for young in args.young.split(","):
            for tasks in (int(count) for count in args.tasks.split(",")):
                samples = {"old": [], "new": []}
                for round_no in range(args.runs):
                    order = ("old", "new") if round_no % 2 == 0 else ("new", "old")
                    for label in order:
                        samples[label].append(run_once(binaries[label], bytecode[label], tasks, args.lines, young))
                rows.append((young, tasks, samples))
                print(f"done: young {young}, {tasks} tasks", file=sys.stderr, flush=True)
    load_note = f"1-minute load {load:.1f} before, {os.getloadavg()[0]:.1f} after"
    if max(load, os.getloadavg()[0]) > BUSY_LOAD:
        load_note += " (busy: rates are rough)"
    print(f"old: {binaries['old']}\nnew: {binaries['new']}")
    print(f"{PROGRAM.name}, {args.lines} lines, median of {args.runs} interleaved runs, {os.cpu_count()} CPUs, "
          f"{load_note}\n")
    print("| young | tasks | collections old / new | GC ms old / new | records/s old / new | new/old | "
          "user+sys s old / new |")
    print("|---|---|---|---|---|---|---|")
    risen = []
    for young, tasks, samples in rows:
        old, new = samples["old"], samples["new"]
        collections = (median(old, "collections"), median(new, "collections"))
        if collections[1] > 1.25 * collections[0] + 1:
            risen.append(f"young {young}, {tasks} tasks")
        print(f"| {young} | {tasks} | {collections[0]:.0f} / {collections[1]:.0f} | "
              f"{median(old, 'gc_ms'):.0f} / {median(new, 'gc_ms'):.0f} | "
              f"{median(old, 'rate'):.0f} / {median(new, 'rate'):.0f} | "
              f"{median(new, 'rate') / median(old, 'rate'):.2f} | "
              f"{median(old, 'cpu'):.2f} / {median(new, 'cpu'):.2f} |")
    if risen:
        print(f"\nCollections rose by more than a quarter: {'; '.join(risen)}. Find out why before the pin moves.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
