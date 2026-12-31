"""Temporary probe of #2488, not for master: why the flush_timeout_ms warning is sometimes missing.

It runs the program of test_a_socket_as_stdout_that_is_full_at_the_end_... many times, and sorts each run without the
warning by what the trace of the VM says about its end (AGENTICA_VM_TRACE=io):

  the warning was cut   "output_start stream=stderr" has no "output_done": the VM gave up the flush, started to write
                        the warning and ended before it went out.
  nothing to warn about stderr has no "output_start" and the last line of stdout is "output_done": the socket took the
                        last bytes within the flush limit.
"""
import json
import os
import re
import statistics
import warnings
from concurrent.futures import ThreadPoolExecutor

import pytest

from tests.agentica_test import PYTHON, compile_text, run, vm_command, vm_environment
from tests.test_vm_stdout import FLOOD_PROGRAM, PEER, PEER_LIMIT, not_wine_socket

RUNS = int(os.environ.get("AGENTICA_PROBE_RUNS") or 400)
AT_ONCE = 3
EVENT = re.compile(r"\+([0-9.]+) io (output_start|output_done|end)(?: stream=(\w+))?")


def verdict(events):
    if not events:
        return "no trace"
    errors = [what for _, what, stream in events if stream == "stderr"]
    output = [what for _, what, stream in events if stream == "stdout"]
    if errors:
        return "stderr written, reader got nothing" if errors[-1] == "output_done" else "the warning was cut"
    return "nothing to warn about" if output[-1:] == ["output_done"] else "stdout full, no warning tried"


def one_run(folder, bytecode, number, traced, ui):
    out, err, trace = (folder / ("%d.%s" % (number, kind)) for kind in ("out", "err", "trace"))
    env = {"AGENTICA_VM_TEST_MAIN_THREAD": "1" if ui else "0"}
    if traced:
        env.update({"AGENTICA_VM_TRACE": "io", "AGENTICA_VM_TRACE_FILE": str(trace)})
    result = run([PYTHON, PEER, "--stdout-file", out, "--stderr-file", err, "--socket", "--read-after-exit",
                  "--pipe-size", "4096", "--", *vm_command(), "--json", "--flush-timeout", "500", "--", bytecode],
                 timeout=PEER_LIMIT, env=vm_environment(env))
    assert result.code == 0, result.stderr
    summary = json.loads(result.stdout)
    data = out.read_bytes()
    events = EVENT.findall(trace.read_text(errors="replace")) if traced else []
    return {"number": number, "status": summary["status"], "exit": summary["exit"], "bytes": len(data),
            "whole": data.endswith(b"\n"), "stderr": err.read_text(errors="replace"), "events": events,
            "warned": '"flush_timeout_ms":500' in err.read_text(errors="replace")}


def spread(rows, key):
    values = sorted(row[key] for row in rows)
    return "none" if not values else "min %.3f median %.3f max %.3f" % (values[0], statistics.median(values), values[-1])


@not_wine_socket
@pytest.mark.parametrize("ui, traced", [(True, True), (True, False), (False, True)],
                         ids=["ui-traced", "ui-plain", "main-traced"])
def test_flush_warning(tmp_path, ui, traced):
    bytecode = compile_text(FLOOD_PROGRAM, "flood", tmp_path)
    with ThreadPoolExecutor(AT_ONCE) as pool:
        rows = list(pool.map(lambda number: one_run(tmp_path, bytecode, number, traced, ui), range(RUNS)))
    good = [row for row in rows if row["warned"]]
    bad = [row for row in rows if not row["warned"]]
    late = [float(row["events"][-1][0]) - float(at) for row in good for at, what, stream in row["events"]
            if (what, stream) == ("output_start", "stderr")]
    report = ["%d runs, %d without the warning" % (len(rows), len(bad)),
              "with the warning: exit s: %s; bytes read: %s" % (spread(good, "exit"), spread(good, "bytes"))]
    if late:
        report.append("from the start of the warning to the end of the VM: median %.4f s, max %.4f s (the limit is 0.2 s)"
                      % (statistics.median(late), max(late)))
    for row in bad:
        report.append("run %(number)d: status %(status)s, exit %(exit).3f s, %(bytes)d bytes read, "
                      "ends with a whole row: %(whole)s, stderr %(stderr)r" % row)
        if traced:
            report.append("  verdict: " + verdict(row["events"]))
            report += ["  +%s %s %s" % event for event in row["events"][-10:]]
    text = "\n".join(report)
    if bad:
        pytest.fail(text, pytrace=False)
    warnings.warn("\n" + text)
