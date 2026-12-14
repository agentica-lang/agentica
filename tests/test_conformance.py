"""tools/conformance.py: every test module is in an area or excluded with a reason, and the report judges evidence."""
import importlib.util
import json
import unittest

import pytest

from tests import agentica_test
from tests.agentica_test import (ROOT, SKIP_BUILD, SKIP_HARNESS, SKIP_HOST_ONLY, SKIP_KNOWN_ISSUE, SKIP_TIER,
                                 TIER_SKIP_REASON, known_issue_reason, skip_reason)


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
    text, ok = evidence(tmp_path, "windows-x86_64", skip_message=skip_reason(SKIP_HOST_ONLY, "SIGALRM does not exist on Windows"))
    assert ok, text
    assert "SIGALRM does not exist on Windows" in text
    assert "Test tier: fast in every area. Golden sweep: sampled." in text


def test_a_host_only_skip_that_is_not_on_the_reviewed_list_is_missing_evidence(tmp_path):
    text, ok = evidence(tmp_path, "linux-x86_64", skip_message=skip_reason(SKIP_HOST_ONLY, "Linux has no such thing"))
    assert not ok
    assert "not on the reviewed list of linux-x86_64" in text
    # The same skip in a Windows-only module is reviewed on the other systems.
    text, ok = evidence(tmp_path, "linux-x86_64", skip_message=skip_reason(SKIP_HOST_ONLY, "Windows handles"),
                        skip_module="tests/test_process_windows.py")
    assert ok, text


@pytest.mark.parametrize("message", ["node is required (not found on PATH)", "host-only: Linux only",
                                     "SKIP-HOSTONLY: Linux only", "SKIP-HOST-ONLY Linux only", "Linux only SKIP-TIER: x"])
def test_a_skip_without_a_known_code_at_its_start_is_missing_evidence(tmp_path, message):
    text, ok = evidence(tmp_path, "macos-arm64", skip_message=message)
    assert not ok
    assert "skipped without a known SKIP- code" in text


def test_a_skip_for_the_test_harness_is_missing_evidence(tmp_path):
    text, ok = evidence(tmp_path, "macos-arm64", skip_message=skip_reason(SKIP_HARNESS, "node is required"))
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
    assert outcome_of(tmp_path, skip_reason(SKIP_HOST_ONLY, text)) == "host-only"
    assert outcome_of(tmp_path, known_issue_reason(99998, text)) == "known-issue"
    assert outcome_of(tmp_path, skip_reason(SKIP_TIER, text)) == "tier"
    assert outcome_of(tmp_path, skip_reason(SKIP_BUILD, text)) == "build"
    assert "skipped for the test harness" in outcome_of(tmp_path, skip_reason(SKIP_HARNESS, text))[0]
    assert outcome_of(tmp_path, TIER_SKIP_REASON) == "tier"


def test_the_tier_skips_of_a_test_case_are_tier_skips_in_the_report(tmp_path):
    class Other(agentica_test.TestCase):
        def test_other(self):
            pass
    if not agentica_test.SLOW:
        Other.test_other = agentica_test.slow(Other.test_other)
    result = unittest.TestResult()
    Other("test_other").run(result)
    with pytest.raises(unittest.SkipTest) as raised:
        Other.setUpClass()
    for reason in (result.skipped[0][1], str(raised.value)):
        assert outcome_of(tmp_path, reason) == "tier", reason


def test_a_case_of_a_special_build_is_counted_apart_and_needs_no_system_to_run_it(tmp_path):
    text, ok = evidence(tmp_path, "linux-x86_64", skip_message=skip_reason(SKIP_BUILD, "needs the GC stress build"))
    assert ok, text
    assert "| special build |" in text and "| processes | 15/15 | 15 | 0 | 0 | 0 | 1 | 0 |" in text
    for platform_name in conformance.PLATFORMS:
        (tmp_path / platform_name).mkdir()
        found = {"tests/a.py::t::ok": "pass", "tests/a.py::t::gcstress": "build"}
        (tmp_path / platform_name / "summary.json").write_text(json.dumps({"platform": platform_name, "cases": found}))
    text, ok = conformance.merge(tmp_path)
    assert ok, text


def test_a_failed_case_and_a_module_that_did_not_finish_are_missing_evidence(tmp_path):
    assert not evidence(tmp_path, "windows-x86_64", failing="tests/test_process.py")[1]
    fill(tmp_path, "windows-x86_64")
    (tmp_path / "network" / "test_vm_tcp.xml").unlink()
    text, ok = conformance.report(tmp_path, "windows-x86_64")
    assert not ok and "did not finish" in text


def test_a_module_that_is_host_only_on_this_system_needs_no_passed_case(tmp_path):
    fill(tmp_path)
    fill_destructive(tmp_path, "linux-x86_64")
    junit(tmp_path, "processes", "test_process_windows", [("skip", skip_reason(SKIP_HOST_ONLY, "needs native Windows"))])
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
    assert not evidence(tmp_path, "windows-x86_64", skip_message=skip_reason(SKIP_KNOWN_ISSUE, "the channel has no test"))[1]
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
