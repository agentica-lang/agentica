"""tools/conformance.py: every test module is in an area or excluded with a reason, and the report judges evidence."""
import ast
import importlib.util
import json
import os
import subprocess
import sys
import unittest

import pytest

from tests import agentica_test
from tests.agentica_test import (ROOT, SKIP_BUILD, SKIP_HARNESS, SKIP_HOST_ONLY, SKIP_KNOWN_ISSUE, SKIP_TIER,
                                 TIER_SKIP_REASON, coded_reason, host_only, known_issue_reason)


def load_conformance():
    spec = importlib.util.spec_from_file_location("agentica_conformance_tool", ROOT / "tools" / "conformance.py")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


conformance = load_conformance()


def test_every_test_module_is_in_an_area_or_excluded_with_a_reason():
    assert conformance.unclassified() == []
    listed = [m for _, mods in conformance.AREAS.values() for m in mods]
    assert len(listed) == len(set(listed)), "a module is in two areas"
    assert not set(listed) & set(conformance.EXCLUDED)
    assert all(conformance.EXCLUDED.values())
    assert set(listed) | set(conformance.EXCLUDED) <= set(conformance.all_modules()), "a listed module does not exist"


def test_the_reviewed_host_only_modules_exist():
    for found in conformance.HOST_ONLY_ALLOWED.values():
        assert found <= set(conformance.all_modules())


def junit(directory, area, module, cases):
    """Write a JUnit file for one module; a case is (outcome, message)."""
    body = []
    for index, (outcome, message) in enumerate(cases):
        inner = {"pass": "", "fail": "<failure message='boom'/>", "skip": f"<skipped message='{message}'/>"}[outcome]
        body.append(f"<testcase classname='tests.{module}' name='case{index}'>{inner}</testcase>")
    target = directory / area
    target.mkdir(parents=True, exist_ok=True)
    (target / (module + ".xml")).write_text(f"<testsuites><testsuite>{''.join(body)}</testsuite></testsuites>")


def fill(directory, system="linux-x86_64", skip_message=None, skip_module="tests/test_vm_stop.py", failing=None):
    """Evidence for every module: one passed case, the given skip in one module, a failing module, and the environment
    of each area."""
    for area, (_, mods) in conformance.AREAS.items():
        (directory / area).mkdir(parents=True, exist_ok=True)
        (directory / area / "env.txt").write_text("slow= sweep=sampled" if area == "golden" else "slow= sweep=")
        for module in mods:
            stem = module.split("/")[-1][:-3]
            cases = [("pass", "")]
            if skip_message and module == skip_module:
                cases.append(("skip", skip_message))
            if module == failing:
                cases.append(("fail", ""))
            junit(directory, area, stem, cases)


def fill_destructive(directory, system):
    cases = "".join(f"<testcase classname='tests.{m.split('/')[-1][:-3]}' name='case'/>"
                    for m in conformance.destructive_modules(system))
    (directory / "destructive").mkdir(parents=True, exist_ok=True)
    (directory / "destructive" / "remove-actions.xml").write_text(f"<testsuites><testsuite>{cases}</testsuite></testsuites>")


def evidence(tmp_path, system, **options):
    fill(tmp_path, system, **options)
    fill_destructive(tmp_path, system)
    return conformance.report(tmp_path, system)


def test_a_report_with_a_passed_case_in_every_module_and_reviewed_host_only_skips_is_evidence(tmp_path):
    text, ok = evidence(tmp_path, "windows-x86_64",
                        skip_message=coded_reason(SKIP_HOST_ONLY, "SIGALRM does not exist on Windows"))
    assert ok, text
    assert "SIGALRM does not exist on Windows" in text
    assert "Test tier: fast in every area. Golden sweep: sampled." in text


def test_a_host_only_skip_that_is_not_on_the_reviewed_list_is_missing_evidence(tmp_path):
    text, ok = evidence(tmp_path, "linux-x86_64", skip_message=coded_reason(SKIP_HOST_ONLY, "Linux has no such thing"))
    assert not ok
    assert "not on the reviewed list of linux-x86_64" in text
    # The same skip in a Windows-only module is reviewed on the other systems.
    text, ok = evidence(tmp_path, "linux-x86_64", skip_message=coded_reason(SKIP_HOST_ONLY, "Windows handles"),
                        skip_module="tests/test_process_windows.py")
    assert ok, text


@pytest.mark.parametrize("message", [
    "node is required (not found on PATH)", "host-only: Linux only", "SKIP-HOSTONLY: Linux only",
    "SKIP-HOST-ONLY Linux only", "Linux only SKIP-TIER: x", "SKIP-HOST-ONLY: ", "SKIP-TIER #12: slow tier only",
    "SKIP-KNOWN-ISSUE: no number"])
def test_a_skip_without_a_known_code_at_its_start_is_missing_evidence(tmp_path, message):
    text, ok = evidence(tmp_path, "macos-arm64", skip_message=message)
    assert not ok
    assert "skipped without a known SKIP- code" in text


def test_a_skip_for_the_test_harness_is_missing_evidence(tmp_path):
    text, ok = evidence(tmp_path, "macos-arm64", skip_message=coded_reason(SKIP_HARNESS, "node is required"))
    assert not ok
    assert "skipped for the test harness" in text


def outcome_of(tmp_path, reason):
    """What the report makes of one skipped case with this reason in a module of no reviewed host-only list."""
    junit(tmp_path, "one", "test_one", [("skip", reason)])
    count = conformance.read_module(tmp_path / "one" / "test_one.xml", "tests/test_one.py")
    return count.problems or count.cases["tests.test_one::case0"]


@pytest.mark.parametrize("text", ["a capability", "the same capability, said in other words"])
def test_the_report_reads_the_code_that_the_test_helpers_write_and_not_the_text_after_it(tmp_path, monkeypatch, text):
    monkeypatch.setitem(conformance.KNOWN_ISSUES, 99998, "synthetic open issue")
    assert set(conformance.SKIP_CLASSES) == {SKIP_HOST_ONLY, SKIP_KNOWN_ISSUE, SKIP_TIER, SKIP_BUILD, SKIP_HARNESS}
    assert outcome_of(tmp_path, coded_reason(SKIP_HOST_ONLY, text)) == "host-only"
    assert outcome_of(tmp_path, known_issue_reason(99998, text)) == "known-issue"
    assert outcome_of(tmp_path, coded_reason(SKIP_TIER, text)) == "tier"
    assert "special-build skip" in outcome_of(tmp_path, coded_reason(SKIP_BUILD, text))[0]
    assert "skipped for the test harness" in outcome_of(tmp_path, coded_reason(SKIP_HARNESS, text))[0]
    assert outcome_of(tmp_path, TIER_SKIP_REASON) == "tier"


def test_the_tier_skips_of_a_test_case_are_tier_skips_in_the_report(tmp_path):
    class Other(agentica_test.TestCase):
        def test_other(self):
            pass
    if not agentica_test.SLOW:
        Other.test_other = agentica_test.slow(Other.test_other)
    # A case run alone skips in run(); in a suite, the class skips in setUpClass first.
    alone, in_suite = unittest.TestResult(), unittest.TestResult()
    Other("test_other").run(alone)
    unittest.TestSuite([Other("test_other")]).run(in_suite)
    reasons = [reason for _, reason in alone.skipped + in_suite.skipped]
    assert reasons[1] == agentica_test.coded_reason(agentica_test.SKIP_TIER, "no cases in this tier"), reasons
    for reason in reasons:
        assert outcome_of(tmp_path, reason) == "tier", reason


def test_a_special_build_skip_is_missing_evidence_since_the_areas_run_the_stock_build(tmp_path):
    text, ok = evidence(tmp_path, "linux-x86_64", skip_message=coded_reason(SKIP_BUILD, "needs the GC stress build"))
    assert not ok
    assert "special-build skip in a conformance run" in text
    fill(tmp_path)
    junit(tmp_path, "tasks", "test_vm_latency", [("skip", coded_reason(SKIP_BUILD, "another binary"))] * 2)
    text, ok = conformance.report(tmp_path, "linux-x86_64")
    assert not ok and "test_vm_latency" in text


def test_other_binary_is_false_for_the_stock_product_and_true_for_another_one(monkeypatch, tmp_path):
    monkeypatch.delenv("AGENTICA_VM_BINARY", raising=False)
    monkeypatch.delenv("AGENTICA_TEST_EXECUTABLE", raising=False)
    assert not agentica_test.other_binary()
    product = ROOT / "dist" / ("agentica.exe" if os.name == "nt" else "agentica")
    monkeypatch.setenv("AGENTICA_TEST_EXECUTABLE", str(product))
    monkeypatch.setenv("AGENTICA_VM_BINARY", str(product.relative_to(ROOT)))
    assert not agentica_test.other_binary()
    monkeypatch.setenv("AGENTICA_VM_BINARY", str(tmp_path / "gcstress" / "agentica"))
    assert agentica_test.other_binary()


@host_only(os.name == "nt", "a symbolic link needs a privilege on Windows")
def test_a_symbolic_link_to_the_product_is_not_another_binary(monkeypatch, tmp_path):
    link = tmp_path / "agentica"
    link.symlink_to(ROOT / "dist" / "agentica")
    monkeypatch.delenv("AGENTICA_TEST_EXECUTABLE", raising=False)
    monkeypatch.setenv("AGENTICA_VM_BINARY", str(link))
    assert not agentica_test.other_binary()


def test_a_tier_skip_is_told_by_the_code_at_its_start():
    assert agentica_test.is_tier_skip("Skipped: SKIP-TIER: x")
    assert agentica_test.is_tier_skip(TIER_SKIP_REASON)
    assert not agentica_test.is_tier_skip("Linux only SKIP-TIER: x")


# What skips or expects a failure: only tests/agentica_test.py uses it, so every skip reason starts with a code. A name
# in ANY_ROOT is refused wherever it comes from; `skip` only from pytest or unittest (the helper of agentica_test is
# `skip` too).
ANY_ROOT = {"skipif", "skipIf", "skipUnless", "importorskip", "SkipTest", "skipTest", "addSkip", "xfail"}
FROM_PYTEST = {"skip", "skipif", "skipIf", "skipUnless", "importorskip", "mark", "SkipTest", "xfail"}
# The code of the tier skips, which only the tier selection writes and reads (this module tests the classifier).
TIER_CODE_FILES = {"agentica_test.py", "conftest.py", "test_conformance.py"}


def dotted(node):
    parts = []
    while isinstance(node, ast.Attribute):
        parts.append(node.attr)
        node = node.value
    if isinstance(node, ast.Name):
        parts.append(node.id)
    return ".".join(reversed(parts))


def raw_skips(path):
    """The lines of a source file that skip a case without the helpers, or use the tier code."""
    found = set()
    for node in ast.walk(ast.parse(path.read_text(encoding="utf-8"))):
        if isinstance(node, ast.ImportFrom) and (node.module or "").split(".")[0] in ("pytest", "_pytest", "unittest"):
            names = {alias.name for alias in node.names} & FROM_PYTEST
            if names:
                found.add((node.lineno, f"from {node.module} import {', '.join(sorted(names))}"))
        elif isinstance(node, (ast.Attribute, ast.Name)):
            name = dotted(node)
            parts = name.split(".")
            if parts[-1] in ANY_ROOT or (parts[-1] == "skip" and len(parts) > 1 and parts[0] in ("pytest", "unittest")):
                found.add((node.lineno, name))
            if parts[-1] == "SKIP_TIER" and path.name not in TIER_CODE_FILES:
                found.add((node.lineno, name))
    return sorted(found)


def test_only_the_helpers_of_agentica_test_skip_a_case():
    found = [f"{path.relative_to(ROOT)}:{line}: {name}"
             for path in sorted((ROOT / "tests").rglob("*.py")) if path.name != "agentica_test.py"
             for line, name in raw_skips(path)]
    assert found == [], "skip through the helpers of tests/agentica_test.py:\n" + "\n".join(found)


RAW = """\
import pytest
import unittest
from pytest import mark
from unittest import SkipTest
from tests.agentica_test import SKIP_TIER, skip

skip(SKIP_TIER, "x")
pytestmark = pytest.mark.skip


@pytest.mark.skip
def test_bare():
    pytest.xfail("x")


class Case(unittest.TestCase):
    def test_raise(self):
        raise SkipTest
"""


def test_the_scan_finds_every_kind_of_raw_skip(tmp_path):
    path = tmp_path / "test_raw.py"
    path.write_text(RAW, encoding="utf-8")
    found = {name for _, name in raw_skips(path)}
    assert found == {"from pytest import mark", "from unittest import SkipTest", "SKIP_TIER", "pytest.mark.skip",
                     "pytest.xfail", "SkipTest"}, found


ROUND_TRIP = """\
import pytest

from tests import agentica_test as at


@at.host_only(True, "a capability")
def test_host():
    pass


@at.known_issue(True, 99998, "a gap")
def test_gap():
    pass


@pytest.fixture
def needs_build():
    at.skip(at.SKIP_BUILD, "a special build")


def test_build(needs_build):
    pass


class Other(at.TestCase):
    def test_other(self):
        pass


if not at.SLOW:
    Other.test_other = at.slow(Other.test_other)
"""


def test_the_junit_file_of_a_real_pytest_run_round_trips_through_the_report(tmp_path, monkeypatch):
    monkeypatch.setitem(conformance.KNOWN_ISSUES, 99998, "synthetic open issue")
    module = tmp_path / "test_round_trip.py"
    module.write_text(ROUND_TRIP, encoding="utf-8")
    report = tmp_path / "round_trip.xml"
    subprocess.run([sys.executable, "-m", "pytest", "-q", "-p", "no:cacheprovider", "--rootdir", str(tmp_path),
                    f"--junitxml={report}", str(module)], cwd=ROOT, env={**os.environ, "PYTHONPATH": str(ROOT)},
                   check=True, capture_output=True, timeout=120)
    count = conformance.read_module(report, "tests/test_round_trip.py")
    outcomes = {name.split("::")[-1]: outcome for name, outcome in count.cases.items()}
    assert outcomes == {"test_host": "host-only", "test_gap": "known-issue", "test_other": "tier"}, count.problems
    assert len(count.problems) == 1 and "special-build skip" in count.problems[0] and "test_build" in count.problems[0]


def test_a_failed_case_and_a_module_that_did_not_finish_are_missing_evidence(tmp_path):
    assert not evidence(tmp_path, "windows-x86_64", failing="tests/test_process.py")[1]
    fill(tmp_path, "windows-x86_64")
    (tmp_path / "network" / "test_vm_tcp.xml").unlink()
    text, ok = conformance.report(tmp_path, "windows-x86_64")
    assert not ok and "did not finish" in text


def test_a_module_that_is_host_only_on_this_system_needs_no_passed_case(tmp_path):
    fill(tmp_path)
    fill_destructive(tmp_path, "linux-x86_64")
    junit(tmp_path, "processes", "test_process_windows",
          [("skip", coded_reason(SKIP_HOST_ONLY, "needs native Windows"))])
    text, ok = conformance.report(tmp_path, "linux-x86_64")
    assert ok, text
    assert "test_process_windows.py is host-only here" in text


def test_a_golden_variant_is_host_only_on_the_other_family_of_systems_only(tmp_path):
    reason = "system-env-case-windows.agc holds the answers of Windows"
    assert conformance.host_only_allowed("linux-x86_64", "tests/test_vm_diff_2.py", reason)
    assert not conformance.host_only_allowed("windows-x86_64", "tests/test_vm_diff_2.py", reason)


def test_a_skip_for_an_open_issue_is_listed_as_an_open_gap_and_the_number_must_be_known(tmp_path, monkeypatch):
    # A made-up open issue: the real list shrinks as the issues close, and may be empty.
    monkeypatch.setitem(conformance.KNOWN_ISSUES, 99998, "synthetic open issue")
    text, ok = evidence(tmp_path, "windows-x86_64", skip_message=known_issue_reason(99998, "the channel has no test"))
    assert ok, text
    assert "Open gaps" in text and "#99998 the channel has no test" in text
    assert not evidence(tmp_path, "windows-x86_64",
                        skip_message=coded_reason(SKIP_KNOWN_ISSUE, "the channel has no test"))[1]
    text, ok = evidence(tmp_path, "windows-x86_64", skip_message=known_issue_reason(99999, "not an issue of the list"))
    assert not ok and "not in KNOWN_ISSUES" in text


def test_the_destructive_group_must_have_run_in_ci_and_every_module_of_it_passed(tmp_path, monkeypatch):
    monkeypatch.setenv("CI", "true")
    fill(tmp_path)
    text, ok = conformance.report(tmp_path, "linux-x86_64")
    assert not ok and "destructive" in text
    fill_destructive(tmp_path, "linux-x86_64")
    assert conformance.report(tmp_path, "linux-x86_64")[1]


def test_a_case_that_ran_on_no_system_fails_the_merge_of_the_summaries(tmp_path):
    cases = {"tests/a.py::t::ok": "pass", "tests/a.py::t::posix": "pass"}
    for platform_name in conformance.PLATFORMS:
        found = dict(cases)
        found["tests/a.py::t::nowhere"] = "host-only" if platform_name != "linux-x86_64" else "known-issue"
        (tmp_path / platform_name).mkdir()
        (tmp_path / platform_name / "summary.json").write_text(json.dumps({"platform": platform_name, "cases": found}))
    text, ok = conformance.merge(tmp_path)
    assert not ok and "ran on no system: tests/a.py::t::nowhere" in text
    for platform_name in conformance.PLATFORMS:
        path = tmp_path / platform_name / "summary.json"
        data = json.loads(path.read_text())
        data["cases"]["tests/a.py::t::nowhere"] = "pass" if platform_name == "windows-x86_64" else "host-only"
        path.write_text(json.dumps(data))
    text, ok = conformance.merge(tmp_path)
    assert ok, text
    # A slow-tier case is skipped everywhere in the fast tier; a system that also names an issue does not change that.
    for platform_name in conformance.PLATFORMS:
        path = tmp_path / platform_name / "summary.json"
        data = json.loads(path.read_text())
        data["cases"]["tests/a.py::t::slow"] = "known-issue" if platform_name == "windows-x86_64" else "tier"
        path.write_text(json.dumps(data))
    text, ok = conformance.merge(tmp_path)
    assert ok, text
    (tmp_path / "macos-arm64" / "summary.json").unlink()
    assert not conformance.merge(tmp_path)[1]
    text, ok = conformance.merge(tmp_path, missing_ok=("macos-arm64",))
    assert ok and "passed on all 4 systems" in text and "| macos-arm64 |" not in text
    assert not conformance.merge(tmp_path, missing_ok=("macos-x86_64",))[1]


def test_a_batch_split_into_areas_gives_the_same_report_as_one_run_per_area(tmp_path):
    per_area, batched = tmp_path / "per-area", tmp_path / "batched"
    fill(per_area, failing="tests/test_cli_check.py")
    fill_destructive(per_area, "linux-x86_64")
    fill_destructive(batched, "linux-x86_64")
    batches = {"golden": ["golden"], "rest": [area for area in conformance.AREAS if area != "golden"]}
    for name, areas in batches.items():
        cases = "".join(path.read_text().split("<testsuite>")[1].split("</testsuite>")[0]
                        for area in areas for path in sorted((per_area / area).glob("*.xml")))
        batch = tmp_path / f"batch-{name}.xml"
        batch.write_text(f"<testsuites><testsuite>{cases}</testsuite></testsuites>")
        env = (per_area / areas[0] / "env.txt").read_text()
        assert conformance.split(batch, batched, areas, env) == []
    assert conformance.report(batched, "linux-x86_64") == conformance.report(per_area, "linux-x86_64")
    assert (batched / "summary.json").read_text() == (per_area / "summary.json").read_text()
