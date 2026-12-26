"""`agentica test` on feature files with step programs.

Each case runs the CLI as a child (`agentica test --json ...`) and compares
the JSON report: statuses, diagnostic codes, lines, and the text and --ai
formats. tests/bdd/handlers.agc holds the shared step handlers. The cases that
need a runner that fails run the front end as an ordinary program with a
stand-in for the binary it starts again (front_end_command and fake_binary: a
shell script, or on Windows a copy of node.exe).
"""
import ast
import contextlib
import json
import os
import re
import shutil
import tempfile
import time
from pathlib import Path

import pytest

from tests.agentica_test import (ROOT, TESTS, UNDER_WINE, Result, binary, cli, front_end_command, report_cases, run,
                                 tool, vm_environment, write_files, SKIP_BUILD, SKIP_HARNESS, skip, skip_if)

# Paths are written with "/" on every system, as the driver reports them (it joins and resolves with "/").
HANDLERS = (TESTS / "bdd" / "handlers.agc").as_posix()
ADDS_TEST = 'def main() -> Void\n  Test.run([Test.test("adds") do\n    Test.eq(1 + 1, 2)\n  end])\nend\n'
CUSTOM = (TESTS / "bdd" / "specs" / "custom.feature").as_posix()


def joined(directory, name):
    """The path of `name` in `directory`, written with "/" like the paths in a report."""
    return (Path(directory) / name).as_posix()


def code_of(item):
    return item["error"]["code"]


def file_error(report):
    return report["files"][0]["error"]


def assert_unwritable_temporary_is_an_infrastructure_error(bdd, scratch, temporary, system_text):
    """`agentica test` with TMPDIR at a folder that cannot be written ends with the infrastructure error that names it
    and the text of the system for the refusal (`system_text`), and leaves the folder empty."""
    result = bdd.agentica_test("--json", scratch / "missing.feature", env={"TMPDIR": temporary}, cwd=scratch)
    assert (result.code, result.stderr) == (2, "")
    problem = file_error(result.json())
    assert problem["code"] == "RUNTIME-BDD-INFRA"
    assert ("cannot make a private directory in %s" % temporary) in problem["message"]
    assert system_text in problem["message"]
    assert os.listdir(temporary) == []


def start_line(problem):
    return problem["range"]["start"]["line"]


def without_chance(value):
    """A report without what differs between two runs of the same suite: the seed and the durations."""
    if isinstance(value, dict):
        return {key: without_chance(item) for key, item in value.items() if key not in ("seed", "duration_ms")}
    if isinstance(value, list):
        return [without_chance(item) for item in value]
    return value


def steps_program(*parts):
    return 'import BDD from "std/bdd"\n\n' + "\n".join(parts) + "\n"


# Waits until every task but main has ended (returned or crashed), so a crash is seen whatever the number of
# schedulers; a yield (Task.sleep(0)) lets the crashing task run first only on one scheduler.
SETTLE = "def settle() -> Void\n  while Task.pending_count() > 0\n    Task.sleep(1)\n  end\nend\n"


def main_running(*steps):
    return "def main() -> Void\n  BDD.run([\n%s\n  ])\nend\n" % ",\n".join("    " + step for step in steps)


class BddCli:
    """`agentica test` for the cases here: a private TMPDIR per run and a suite folder under the test's `tmp_path`."""

    def __init__(self, tmp_path):
        self.tmp_path = tmp_path

    def agentica_test(self, *args, env=None, cwd=None, binary_path=None):
        """`agentica test`; with binary_path, the front end runs as an ordinary program that starts that path (a
        script) in place of the binary."""
        test_env = dict(env or {})
        if "TMPDIR" not in test_env:
            # A normal case never sweeps another case's private handoff folder.
            test_env["TMPDIR"] = tempfile.mkdtemp(prefix="agentica-bdd-run-tmp-", dir=self.tmp_path)
        if binary_path is not None:
            return run(front_end_command(binary_path, "test", *args), env=vm_environment(test_env), cwd=cwd)
        return run(cli() + ["test", *args], env=vm_environment(test_env), cwd=cwd)

    def json_test(self, *args, **options):
        """Returns (exit code, parsed report); stderr must stay empty."""
        result = self.agentica_test("--json", *args, **options)
        assert result.stderr == "", result
        return result.code, result.json()

    def make_suite(self, files, prefix="agentica-bdd-"):
        """A resolved temp dir holding the given files (name -> text); removed when the test ends."""
        directory = Path(tempfile.mkdtemp(prefix=prefix, dir=self.tmp_path)).resolve()
        write_files(directory, files)
        return directory

    def suite(self, files):
        """A temp directory with the given files (name -> text); returns its path as a Path."""
        return self.make_suite(files)


@pytest.fixture
def bdd(tmp_path):
    """The `agentica test` helper of this module, with a per-test scratch folder."""
    return BddCli(tmp_path)


def test_a_report_that_is_not_json_fails_with_the_exit_code_and_both_streams():
    # A Windows run of `agentica test --json` once printed nothing; the failure must name the exit code (#1098).
    with pytest.raises(AssertionError, match=r"exit code: 3\nstdout: ''\nstderr: 'gone'"):
        Result(3, "", "gone").json()

def test_the_custom_suite_passes_in_the_three_formats_with_outline_names_and_quiet_handlers(bdd):
    status, report = bdd.json_test(CUSTOM, CUSTOM, "--steps", HANDLERS)
    assert status == 0
    assert report["ok"] is True
    assert report["passed"] == 4
    assert [item["name"] for item in report_cases(report)] == [
        "Remember 7", "Remember -3", "Doc String and Data Table", "Quoted capture"]
    for style in ([], ["--ai"]):
        result = bdd.agentica_test(*style, CUSTOM, "--steps", HANDLERS)
        assert result.code == 0
        assert result.stderr == ""
        assert result.stdout == (
            "PASS Custom Agentica steps / Remember 7\nPASS Custom Agentica steps / Remember -3\n"
            "PASS Custom Agentica steps / Doc String and Data Table\nPASS Custom Agentica steps / Quoted capture\n"
            "4 passed, 0 failed, 0 skipped, 0 not executed, 0 file errors\n")


def test_a_program_under_test_is_compiled_again_for_a_scenario_that_sets_where_packages_are_found(bdd):
    """`BDD.given_program` compiles a program once per run (#1458), but AGENTICA_PATH from `given_env` changes which
    library an import reads, so each value gets its own compile."""
    directory = bdd.suite({
        "app.agc": 'import Lib from "pkg/lib/name"\n\ndef main() -> Void\n  puts(Lib.name())\nend\n'})
    for name in ("a", "b"):
        (directory / name / "lib").mkdir(parents=True)
        (directory / name / "lib" / "name.agc").write_text('def name() -> String = "%s"\n' % name,
                                                           encoding="utf-8")
    scenario = ('Scenario: %s\nGiven the environment variable "AGENTICA_PATH" is "%s"\n'
                'And the Agentica program "app.agc"\nThen I receive the line "%s" within 10000 milliseconds\n')
    roots = [(name, json.dumps(str(directory / name))[1:-1]) for name in ("a", "b", "a")]
    (directory / "a.feature").write_text(
        "Feature: A\n" + "".join(scenario % (name, root, name) for name, root in roots), encoding="utf-8")
    status, report = bdd.json_test(directory, env={"AGENTICA_PATH": ""})
    assert (status, report["passed"]) == (0, 3), report


def test_the_runner_and_the_steps_the_binary_carries_give_the_report_of_ones_compiled_from_the_sources(bdd):
    """The binary starts its own compiled runner and default step program (`run --embedded`); a front end that
    reads the std/ sources from a folder compiles them. Both must report the same."""
    steps = ('Given the Agentica program "hello.agc"\nWhen I close stdin\n'
             'Then I receive the line "%s" within 5000 milliseconds\n')
    directory = bdd.suite({
        "hello.agc": 'def main() -> Void\n  puts("hi")\nend\n',
        "a.feature": "Feature: A\nScenario: right\n" + steps % "hi" + "Scenario: wrong\n" + steps % "bye",
        "c_test.agc": ADDS_TEST,
        "d.feature": "Feature: D\nScenario: d\nThen an undefined step\n"})
    carried = bdd.json_test(directory)
    compiled = bdd.json_test(directory, binary_path=binary())
    assert carried[0] == compiled[0]
    assert without_chance(carried[1]) == without_chance(compiled[1])
    assert (carried[1]["passed"], carried[1]["failed"]) == (2, 2)


def test_the_programs_the_binary_carries_are_the_texts_the_driver_compiles_without_them():
    """mk/bootstrap.mk compiles compiler/embedded/*.agc into the binary; the driver has the same two texts for a front
    end that reads the std/ sources from a folder."""
    driver = (ROOT / "compiler" / "bdd" / "bdd_driver.agc").read_text()
    for name, constant in (("runner", "RUNNER_ROOT"), ("steps", "DEFAULT_STEPS")):
        literal = re.search(r'^%s = "(.*)"$' % constant, driver, re.M).group(1)
        assert ast.literal_eval('"%s"' % literal) == (ROOT / "compiler" / "embedded" / (name + ".agc")).read_text(), name


def test_a_failing_crashing_exiting_or_looping_handler_fails_only_its_scenario(bdd):
    directory = bdd.suite({
        "a.feature": "Feature: invalid\nScenario: empty\n",
        "b.feature": ("Feature: Failures\nScenario: assertion\nThen an assertion fails\nAnd scenario state is empty\n"
                      "Scenario: no checks\nThen scenario state is empty\nAnd nothing is checked\n"
                      "Scenario: runtime\nThen execution crashes\n"
                      "Scenario: premature\nThen execution exits\n"
                      "Scenario: budget\nThen execution loops\n"
                      'Scenario: unknown\nGiven the Agentica program "missing.agc"\nThen missing definition\n'
                      "Scenario: later\nThen scenario state is empty\n"),
        "c.feature": "Feature: Last\nScenario: last\nThen scenario state is empty\n"})
    status, report = bdd.json_test(directory, "--steps", HANDLERS)
    assert status == 1
    assert (report["passed"], report["failed"], report["file_errors"]) == (2, 6, 1)
    assert file_error(report)["code"] == "PARSE-GHERKIN-EMPTY"
    results = report_cases(report)
    assert [code_of(item) for item in results[:6]] == [
        "RUNTIME-BDD-ASSERTION", "RUNTIME-BDD-NO-ASSERTION", "RUNTIME-DIVISION-BY-ZERO",
        "RUNTIME-BDD-PREMATURE-EXIT", "RUNTIME-STEP-LIMIT", "CHECK-BDD-UNDEFINED"]

    def statuses(item):
        return [step["status"] for step in item["steps"]]

    assert [statuses(results[0]), statuses(results[1]), statuses(results[5])] == [
        ["failed", "not_executed"], ["passed", "failed"], ["not_executed", "failed"]]
    assertion = results[0]["error"]
    assert (assertion["file"], start_line(assertion)) == (joined(directory, "b.feature"), 3)
    crash = results[2]["error"]
    assert (crash["file"], start_line(crash)) == (HANDLERS, 35)
    assert results[5]["error"]["actual"] == '"missing definition"'


def test_a_failed_check_points_at_its_step_keyword_and_outline_rows_have_their_own_names(bdd):
    steps = steps_program(
        'def main() -> Void\n  BDD.run([\n    BDD.step("a check passes") do |ctx, _| BDD.assert(ctx, true, "ok") end,\n'
        '    BDD.step("{int} is small") do |ctx, args|\n      BDD.assert(ctx, args[0].to_i! < 5, "too big")\n'
        '    end,\n  ])\nend')
    directory = bdd.suite({
        "steps.agc": steps,
        "plain.feature": "Feature: Plain\n\n  Scenario: plain\n    When a check passes\n    Then 9 is small\n",
        "background.feature": ("Feature: Background\n\n  Background:\n    Given a check passes\n"
                              "    Then 9 is small\n\n  Scenario: later\n    When a check passes\n"),
        "bad.feature": "Feature: Bad\n\n    Rule: nope\n",
        "outline.feature": ("Feature: Outline\n\n  Scenario Outline: row\n    Then <n> is small\n\n  Examples:\n"
                            "    | kind   | n |\n    | sqlite | 2 |\n    | sqlite | 9 |\n    | pg     | 9 |\n\n"
                            "  Scenario Outline: edge <n>\n    Then <n> is small\n\n  Examples:\n"
                            "    | n | note   |\n    | 1 |        |\n    | 7 | a\\nb   |\n    | 7 | a\\nb   |\n")})
    # Tab and CRLF indentation, and a form feed before the keyword, which `strip` removes like blanks.
    with open(joined(directory, "crlf.feature"), "wb") as out:
        out.write(b"Feature: Crlf\r\n\r\n\tScenario: tabs\r\n\t\tThen 9 is small\r\n"
                  b"\tScenario: form feed\r\n\x0c  Then 9 is small\r\n")
    steps_file = joined(directory, "steps.agc")

    def failures(name):
        """(scenario name, line, column) of each failed scenario of the feature; step and error agree."""
        feature = joined(directory, name + ".feature")
        status, report = bdd.json_test(feature, "--steps", steps_file)
        assert status == 1
        found = []
        for item in report_cases(report):
            if item["status"] == "failed":
                start = item["error"]["range"]["start"]
                assert item["error"]["file"] == feature
                assert [step["location"] for step in item["steps"] if step["status"] == "failed"] == [
                    {"file": feature, "line": start["line"], "column": start["column"]}]
                found.append((item["name"], start["line"], start["column"]))
        return report, found

    assert failures("plain")[1] == [("plain", 5, 5)]
    assert failures("background")[1] == [("later", 5, 5)]
    assert failures("crlf")[1] == [("tabs", 4, 3), ("form feed", 6, 4)]
    report, found = failures("outline")
    assert found == [("row (sqlite, 9)", 4, 5), ("row (pg, 9)", 4, 5), ("edge 7 (a\\nb)", 13, 5),
                     ("edge 7 (a\\nb)", 13, 5)]
    assert [item["name"] for item in report_cases(report)][:5] == [
        "row (sqlite, 2)", "row (sqlite, 9)", "row (pg, 9)", 'edge 1 ("")', "edge 7 (a\\nb)"]
    # Identical rows keep one name; their example places tell them apart.
    assert [item["example"]["line"] for item in report_cases(report)[-2:]] == [18, 19]

    feature = joined(directory, "outline.feature")
    _, one = bdd.json_test(feature, "--steps", steps_file, "--only", "(sqlite, 9)")
    assert [item["name"] for item in report_cases(one)] == ["row (sqlite, 9)"]
    text = bdd.agentica_test(feature, "--steps", steps_file).stdout
    assert "FAIL Outline / edge 7 (a\\nb)\n%s:13:5 [RUNTIME-BDD-ASSERTION] too big\n" % feature in text
    ai = bdd.agentica_test("--ai", feature, "--steps", steps_file).stdout
    assert "FAIL Outline / edge 7 (a\\nb) | %s:13:5 [RUNTIME-BDD-ASSERTION] too big\n" % feature in ai

    # Only a step's place starts at its keyword: a parse error keeps column 1.
    _, bad = bdd.json_test(joined(directory, "bad.feature"), "--steps", steps_file)
    assert (file_error(bad)["code"], file_error(bad)["range"]["start"]) == (
        "PARSE-GHERKIN-UNSUPPORTED", {"line": 3, "column": 1})


def test_an_outline_replaces_only_the_columns_and_keeps_any_other_angle_text_as_written(bdd):
    steps = steps_program(main_running(
        'BDD.step("<input type=\\"checkbox\\"> is row {int} of <br>") do |ctx, args|\n'
        '      BDD.assert(ctx, args[0] == "1" or args[0] == "2", "markup was changed")\n    end',
        'BDD.step("the C file is:") do |ctx, _|\n'
        '      BDD.assert(ctx, BDD.doc_string(ctx) == "#include <pthread.h>\\n/* 1 and <not_a_column> */\\n// row 1",'
        ' "the doc string differs: " + BDD.doc_string(ctx))\n    end'))
    row = '    Then <input type="checkbox"> is row <id> of <br>\n'
    doc = '    Then the C file is:\n      """c\n      #include <pthread.h>\n      /* <id> and <not_a_column> */\n      // row <id>\n      """\n'
    directory = bdd.suite({
        "steps.agc": steps,
        "outline.feature": ("Feature: Outline\n\n  Scenario Outline: row <id> of <other>\n%s%s\n  Examples:\n    | id |\n    | 1 |\n"
                            % (row, doc)),
        "typo.feature": "Feature: Typo\n\n  Scenario Outline: row\n%s\n  Examples:\n    | id |\n    | 1 |\n" % row.replace("<id>", "<idd>")})
    status, report = bdd.json_test(joined(directory, "outline.feature"), "--steps", joined(directory, "steps.agc"))
    assert status == 0
    assert [(item["name"], item["status"]) for item in report_cases(report)] == [("row 1 of <other>", "passed")]
    # A misspelled column is not replaced: the step text is then undefined, not a parse error.
    status, report = bdd.json_test(joined(directory, "typo.feature"), "--steps", joined(directory, "steps.agc"))
    assert status == 1
    [case] = report_cases(report)
    undefined = [step for step in case["steps"] if step["error"]]
    assert [(step["error"]["code"], step["text"]) for step in undefined] == [
        ("CHECK-BDD-UNDEFINED", '<input type="checkbox"> is row <idd> of <br>')]


def test_a_crashing_handler_shows_its_stack_in_the_text_and_ai_reports(bdd):
    directory = bdd.suite({"crash.feature": "Feature: Crash\nScenario: runtime\nThen execution crashes\n"})
    feature = joined(directory, "crash.feature")
    place = HANDLERS + ":35:16"
    text = bdd.agentica_test(feature, "--steps", HANDLERS)
    assert text.code == 1
    assert ("[RUNTIME-DIVISION-BY-ZERO] division by zero\n  stack, innermost first:\n    crash at "
            + place + "\n    serve at std/bdd.agc:") in text.stdout
    ai = bdd.agentica_test("--ai", feature, "--steps", HANDLERS)
    assert ai.code == 1
    assert ("division by zero | stack crash at " + place + "; serve at std/bdd.agc:") in ai.stdout


def test_tasks_may_assert_must_end_before_the_handler_returns_and_a_crashing_task_fails_its_scenario(bdd):
    steps = steps_program(
        "struct Job\n  ctx: BDD.Context\n  n: Int\nend\n",
        'def worker(job: Job) -> BDD.Context\n  Task.sleep(0)\n  return BDD.assert(job.ctx, job.n > 0, "worker")\nend\n',
        "def wait(n: Int) -> Int\n  Task.sleep(60000)\n  return n\nend\n",
        "def crash(n: Int) -> Int\n  return 1 / n\nend\n",
        SETTLE,
        main_running(
            'BDD.step("state is concurrent") do |ctx, _|\n'
            "      tasks = [1, 2, 3, 4].map do |n| Task.spawn(&worker, Job(ctx: ctx, n: n)) end\n"
            "      done = tasks.map do |task| Task.await(task) end\n"
            '      BDD.set(ctx, "1", JSON.from(done.size))\n    end',
            'BDD.step("tasks are pending") do |ctx, _|\n      _task = Task.spawn(&wait, 0)\n      ctx\n    end',
            'BDD.step("a task crashes") do |ctx, _|\n      _task = Task.spawn(&crash, 0)\n      settle()\n      ctx\n    end',
            'BDD.step("later works") do |ctx, _| BDD.assert(ctx, not BDD.get(ctx, "1").ok?, "state leaked") end'))
    directory = bdd.suite({
        "tasks.feature": ("Feature: Tasks\nScenario: parallel\nThen state is concurrent\n"
                          "Scenario: pending\nThen tasks are pending\n"
                          "Scenario: failure\nThen a task crashes\n"
                          "Scenario: later\nThen later works\n"),
        "steps.agc": steps,
        "early.agc": steps_program("def wait(n: Int) -> Int\n  Task.sleep(60000)\n  return n\nend\n",
                                   "def main() -> Void\n  _task = Task.spawn(&wait, 0)\n  BDD.run([])\nend"),
        "crashed.agc": steps_program("def crash(n: Int) -> Int\n  return 1 / n\nend\n", SETTLE,
                                     "def main() -> Void\n  _task = Task.spawn(&crash, 0)\n  settle()\n  BDD.run([])\nend")})
    feature = joined(directory, "tasks.feature")
    status, report = bdd.json_test(feature, "--steps", joined(directory, "steps.agc"))
    assert status == 1
    assert [item["status"] for item in report_cases(report)] == ["passed", "failed", "failed", "passed"]
    assert [code_of(item) for item in report_cases(report)[1:3]] == [
        "RUNTIME-BDD-PENDING-TASKS", "RUNTIME-TASK-CRASHED"]
    assert "RUNTIME-DIVISION-BY-ZERO" in report_cases(report)[2]["error"]["message"]
    _, early = bdd.json_test(feature, "--steps", joined(directory, "early.agc"))
    assert file_error(early)["code"] == "RUNTIME-BDD-PENDING-TASKS"
    assert report_cases(early) == []
    _, crashed = bdd.json_test(feature, "--steps", joined(directory, "crashed.agc"))
    assert file_error(crashed)["code"] == "RUNTIME-TASK-CRASHED"
    assert report_cases(crashed) == []


def test_a_service_keeps_a_native_resource_across_the_steps_of_one_scenario_and_not_into_the_next(bdd):
    """A socket pair (not JSON) opened by one step is used by the next ones through the closure kept with `keep`."""
    steps = steps_program(
        "def open_pair(ctx: BDD.Context, args: List[String]) -> BDD.Context\n"
        '  listener = TCP.listen("127.0.0.1", 0).unwrap!\n'
        '  client = TCP.connect("127.0.0.1", TCP.local_port(listener), 5000).unwrap!\n'
        "  server = TCP.accept(listener, 5000).unwrap!\n"
        '  return BDD.keep(ctx, "pair") do |request|\n'
        '    try TCP.send(client, JSON.encode(request) + "\\n", 5000)\n'
        "    JSON.parse(try TCP.read_line(server, 5000))\n"
        "  end\n"
        "end\n",
        main_running(
            'BDD.step("a socket pair") do |ctx, args| open_pair(ctx, args) end',
            'BDD.step("a broken service") do |ctx, _|\n'
            '      BDD.keep(ctx, "broken") do |_| error("broken") end\n    end',
            'BDD.step("the broken service fails") do |ctx, _|\n'
            '      BDD.assert(ctx, not BDD.call(ctx, "broken", JSON.null()).ok?, "the error was lost")\n    end',
            'BDD.step("the pair carries {int}") do |ctx, args|\n'
            '      reply = BDD.call(ctx, "pair", JSON.from(args[0].to_i!))\n'
            "      BDD.assert(ctx, reply.ok? and JSON.int(reply.unwrap!).unwrap! == args[0].to_i!, \"wrong reply\")\n    end",
            'BDD.step("there is no pair") do |ctx, _|\n'
            '      BDD.assert(ctx, not BDD.call(ctx, "pair", JSON.null()).ok?, "service leaked between scenarios")\n    end'))
    directory = bdd.suite({
        "steps.agc": steps,
        "services.feature": ("Feature: Services\nBackground:\nGiven a socket pair\nAnd a broken service\n"
                             "Scenario: kept\nThen the pair carries 1\nAnd the pair carries 2\n"
                             "Scenario: error\nThen the broken service fails\n"),
        "fresh.feature": "Feature: Fresh\nScenario: fresh\nThen there is no pair\n"})
    status, report = bdd.json_test(joined(directory, "fresh.feature"), joined(directory, "services.feature"),
                                   "--steps", joined(directory, "steps.agc"))
    assert (status, report["passed"]) == (0, 3), str(report)


def test_a_step_program_with_invalid_utf8_is_one_file_error_at_the_bad_byte(bdd):
    directory = bdd.suite({"steps.feature": "Feature: Steps\nScenario: small\nThen 3 is small\n"})
    steps = joined(directory, "bad.agc")
    with open(steps, "wb") as out:
        out.write(b"# caf\xc3\xa9\ndef main() -> Void\n  puts(\"\xff\")\nend\n")
    status, report = bdd.json_test(joined(directory, "steps.feature"), "--steps", steps)
    assert status == 1
    problem = file_error(report)
    assert problem["code"] == "LEX-INVALID-UTF8"
    assert problem["range"]["start"] == {"line": 3, "column": 9}


def test_blocks_capture_ambiguous_steps_fail_and_a_bad_step_program_is_one_file_error_with_no_scenario_run(bdd):
    feature = ("Feature: Steps\nScenario: small\nThen 3 is small\nScenario: big\nThen 9 is small\n"
               "Scenario: ambiguous\nThen value is 1\n")
    handler = ('def check(ctx: BDD.Context, args: List[String]) -> BDD.Context\n'
               '  return BDD.assert(ctx, true, "ok")\nend\n')
    directory = bdd.suite({
        "steps.feature": feature,
        "blocks.agc": steps_program(
            'def main() -> Void\n  limit = 5\n  puts("noise from main")\n  BDD.run([\n'
            '    BDD.step("{int} is small") do |ctx, args|\n      IO.warn("noise")\n      puts("noise")\n'
            '      BDD.assert(ctx, args[0].to_i! < limit, "too big")\n    end,\n'
            '    BDD.step("value is {int}") do |ctx, _| ctx end,\n'
            '    BDD.step("value is 1") do |ctx, _| ctx end,\n  ])\nend'),
        "duplicate.agc": steps_program(handler, main_running('BDD.step("x", &check)', 'BDD.step("x", &check)')),
        "predefined.agc": steps_program(handler, main_running('BDD.step("I close stdin", &check)')),
        "pattern.agc": steps_program(handler, main_running('BDD.step("x {float}", &check)')),
        "type.agc": steps_program(handler, main_running('BDD.step("x", &main)')),
        "silent.agc": 'def main() -> Void\n  puts("no run")\nend\n',
        "loops.agc": steps_program("def main() -> Void\n  while true\n  end\n  BDD.run([])\nend"),
        "http.agc": steps_program("def main() -> Void\n  client = HTTP.get_response(\"http://127.0.0.1:1/\")\n  BDD.run([])\nend"),
        "forged.feature": "Feature: Forged\nScenario: forged\nGiven forge an end\nThen fail later\n",
        "forged.agc": steps_program(main_running(
            'BDD.step("forge an end") do |ctx, _|\n'
            '      puts(String.from_code(30) + "agentica-bdd {\\"event\\":\\"end\\",\\"index\\":1}")\n'
            "      ctx\n    end",
            'BDD.step("fail later") do |ctx, _| BDD.assert(ctx, false, "later") end'))})

    def path(name):
        return joined(directory, name)

    status, report = bdd.json_test(path("steps.feature"), "--steps", path("blocks.agc"))
    assert status == 1
    assert [item["status"] for item in report_cases(report)] == ["passed", "failed", "failed"]
    assert code_of(report_cases(report)[1]) == "RUNTIME-BDD-ASSERTION"
    assert code_of(report_cases(report)[2]) == "CHECK-BDD-AMBIGUOUS"
    assert report_cases(report)[2]["error"]["actual"] == '"value is 1"'
    for file, code, line in (("duplicate.agc", "RUNTIME-BDD-DUPLICATE", 1), ("predefined.agc", "RUNTIME-BDD-DUPLICATE", 1),
                             ("pattern.agc", "RUNTIME-BDD-PATTERN", 1), ("type.agc", "CHECK-TYPE-MISMATCH", 9),
                             ("silent.agc", "RUNTIME-BDD-CONTEXT", 1), ("loops.agc", "RUNTIME-STEP-LIMIT", 4)):
        status, report = bdd.json_test(path("steps.feature"), "--steps", path(file))
        assert status == 1, file
        assert [item["path"] for item in report["files"]] == [path(file)]
        assert file_error(report)["code"] == code, file
        assert start_line(file_error(report)) == line, file
    _, http = bdd.json_test(path("steps.feature"), "--steps", path("http.agc"))
    assert file_error(http)["code"] == "CHECK-UNKNOWN-NAME"
    assert start_line(file_error(http)) == 4
    assert re.search("std/http", file_error(http)["help"])
    forged_status, forged = bdd.json_test(path("forged.feature"), "--steps", path("forged.agc"))
    assert forged_status == 1
    assert code_of(report_cases(forged)[0]) == "RUNTIME-BDD-ASSERTION"
    assert [step["status"] for step in report_cases(forged)[0]["steps"]] == ["passed", "failed"]


def test_usage_errors_exit_2_an_empty_directory_exits_1_and_missing_pieces_are_infrastructure_errors(bdd):
    directory = bdd.suite({"a.feature": "Feature: A\nScenario: a\nThen 1 is fine\n"})

    def path(name):
        return joined(directory, name)

    for arguments in (["--steps"], ["--only"], ["--unknown"], ["--steps", "a.agc", "--steps", "b.agc"],
                      ["--jobs"], ["--jobs", "0"], ["--jobs", "-1"], ["--jobs", "x"], ["--jobs", "1025"],
                      ["--jobs", "2", "--jobs", "3"]):
        status, report = bdd.json_test(*arguments)
        assert status == 2, str(arguments)
        assert file_error(report)["code"] == "RUNTIME-BDD-USAGE"
    empty = path("empty")
    os.mkdir(empty)
    status, report = bdd.json_test(empty)
    assert status == 1
    assert file_error(report)["code"] == "CHECK-BDD-EMPTY"
    for arguments in ([path("missing.feature")], [path("a.feature"), "--steps", path("none.agc")]):
        status, report = bdd.json_test(*arguments)
        assert status == 2
        assert file_error(report)["code"] == "RUNTIME-BDD-INFRA"
    # Without the binary nothing can run: the driver answers with its own message in the format of the report.
    fake = path("no-binary")
    for style in ("--json", "--ai"):
        result = bdd.agentica_test(style, path("a.feature"), binary_path=fake)
        assert result.code == 2, style
        assert re.search("cannot find agentica at .*no-binary", result.stdout), style
        assert result.stderr == ""


def test_without_paths_specs_and_test_are_searched_and_the_empty_message_says_which_were_missing(bdd):
    scratch = bdd.make_suite({"nothing.txt": ""}, "agentica-bdd-default-")
    messages = []
    for folder in (None, "specs"):
        if folder:
            os.mkdir(scratch / folder)
        result = bdd.agentica_test("--json", cwd=scratch)
        assert result.code == 1
        problem = file_error(result.json())
        assert (problem["code"], problem["file"]) == ("CHECK-BDD-EMPTY", (scratch / "specs").as_posix() + "/")
        messages.append(problem["message"])
    assert messages == ["no .feature or *_test.agc files found: neither specs/ nor test/ exists",
                        "no .feature or *_test.agc files found"]


def test_a_steps_agc_near_the_paths_is_the_step_program_unless_steps_names_another(bdd):
    feature = "Feature: Answer\nScenario: right\nThen the answer is 4\n"

    def answer(passes):
        return steps_program(main_running(
            'BDD.step("the answer is {int}") do |ctx, _| BDD.assert(ctx, %s, "no") end' % passes))

    project = bdd.suite({"other.agc": answer("false")})
    bare = bdd.suite({})
    for directory in (project, bare):
        (directory / "specs" / "auth").mkdir(parents=True)
        (directory / "specs" / "a.feature").write_text(feature, encoding="utf-8")
        (directory / "specs" / "auth" / "b.feature").write_text(feature, encoding="utf-8")
    (project / "specs" / "steps.agc").write_text(answer("true"), encoding="utf-8")

    def statuses(*args, cwd):
        status, report = bdd.json_test(*args, cwd=cwd)
        return status, [item["status"] for item in report_cases(report)], report

    # The default folders, a folder or a file named on the command line, and a subfolder or a file below the folder
    # that holds steps.agc; also from another working folder, where only the folder of the path counts.
    assert statuses(cwd=project)[:2] == (0, ["passed", "passed"])
    assert statuses("specs/auth", cwd=project)[:2] == (0, ["passed"])
    assert statuses("specs/a.feature", cwd=project)[:2] == (0, ["passed"])
    assert statuses(joined(project, "specs"), cwd=bare)[:2] == (0, ["passed", "passed"])
    assert statuses(joined(project, "specs/a.feature"), cwd=bare)[:2] == (0, ["passed"])
    # The search stops at the working directory: steps.agc above it is not used, for the folder or a path below it.
    outer = bdd.suite({"steps.agc": answer("true")})
    (outer / "proj" / "specs").mkdir(parents=True)
    (outer / "proj" / "specs" / "a.feature").write_text(feature, encoding="utf-8")
    for path, cwd in ((".", project / "specs" / "auth"), ("specs/a.feature", outer / "proj")):
        status, cases, report = statuses(path, cwd=cwd)
        assert (status, cases) == (1, ["failed"])
        assert code_of(report_cases(report)[0]) == "CHECK-BDD-UNDEFINED"
    # --steps wins.
    assert statuses("--steps", joined(project, "other.agc"), cwd=project)[:2] == (1, ["failed", "failed"])
    # No steps.agc: every step is undefined, as before.
    status, cases, report = statuses(cwd=bare)
    assert (status, cases) == (1, ["failed", "failed"])
    assert code_of(report_cases(report)[0]) == "CHECK-BDD-UNDEFINED"


def test_two_different_steps_agc_files_are_a_usage_error_and_a_unit_test_run_never_compiles_one(bdd):
    steps = steps_program(main_running('BDD.step("the answer is {int}") do |ctx, _| BDD.assert(ctx, true, "no") end'))
    directory = bdd.suite({})
    for name in ("specs", "test"):
        (directory / name).mkdir()
        (directory / name / "steps.agc").write_text(steps, encoding="utf-8")
        (directory / name / "a.feature").write_text("Feature: A\nScenario: s\nThen the answer is 4\n", encoding="utf-8")
    status, report = bdd.json_test(cwd=directory)
    assert status == 2
    assert report["files"][0]["error"]["code"] == "RUNTIME-BDD-USAGE"
    # --steps settles it.
    status, report = bdd.json_test("--steps", joined(directory, "specs/steps.agc"), cwd=directory)
    assert (status, [item["status"] for item in report_cases(report)]) == (0, ["passed", "passed"])
    # A folder that holds no feature is not searched, so its steps.agc does not count.
    (directory / "test" / "a.feature").unlink()
    (directory / "test" / "adds_test.agc").write_text(ADDS_TEST, encoding="utf-8")
    status, report = bdd.json_test(cwd=directory)
    assert (status, report["passed"]) == (0, 2)
    # Without a feature file the broken test/steps.agc is not compiled.
    units = bdd.suite({})
    (units / "test").mkdir()
    (units / "test" / "steps.agc").write_text("this does not compile", encoding="utf-8")
    (units / "test" / "adds_test.agc").write_text(ADDS_TEST, encoding="utf-8")
    status, report = bdd.json_test(cwd=units)
    assert (status, report["passed"], report["file_errors"]) == (0, 1, 0)


TAGGED = """@suite
Feature: Tagged

  @fast
  Scenario: one
    Then it holds

  @db @slow
  Scenario: two
    Then it holds

  @db
  Scenario: three
    Then it skips
    And it fails if run

  Scenario Outline: out <n>
    Then it holds

    @a
    Examples:
      | n |
      | 1 |

    @b
    Examples:
      | n |
      | 2 |
"""

SKIPPING = steps_program(main_running(
    'BDD.step("it holds") do |ctx, _| BDD.assert(ctx, true, "no") end',
    'BDD.step("it skips") do |ctx, _| BDD.skip(ctx, "needs a database") end',
    'BDD.step("it fails if run") do |ctx, _| BDD.assert(ctx, false, "ran after the skip") end',
    'BDD.step("the database is down") do |ctx, _| BDD.skip(ctx, "no database\\nat all") end'))

BACKGROUND = """Feature: Background skip

  Background:
    Given the database is down

  Scenario: first
    Then it fails if run

  Scenario: second
    Then it fails if run
"""


def test_tags_select_scenarios_and_a_step_can_skip_its_scenario(bdd):
    directory = bdd.suite({"t.feature": TAGGED, "steps.agc": SKIPPING})
    feature = joined(directory, "t.feature")
    steps = joined(directory, "steps.agc")

    def names(*tags):
        status, report = bdd.json_test(feature, "--steps", steps, *tags)
        return status, [(item["name"], item["status"]) for item in report_cases(report)], report

    # Everything runs without --tags; the skipped scenario is not a failure and its later steps do not run.
    status, cases, report = names()
    assert (status, [state for _, state in cases]) == (0, ["passed", "passed", "skipped", "passed", "passed"])
    assert (report["passed"], report["failed"], report["skipped"], report["not_executed"]) == (4, 0, 1, 0)
    skipped = report_cases(report)[2]
    assert (skipped["reason"], skipped["error"]) == ("needs a database", None)
    assert [step["status"] for step in skipped["steps"]] == ["skipped", "not_executed"]
    assert [item["reason"] for item in report_cases(report)[:2]] == [None, None]

    # A tag of the Feature reaches every scenario, one of an Examples block only its rows.
    assert names("--tags", "@suite")[1] == cases
    assert names("--tags", "@db and not @slow")[1] == [("three", "skipped")]
    assert [name for name, _ in names("--tags", "@fast or @b")[1]] == ["one", "out 2"]
    assert [name for name, _ in names("--tags", "not @db and not @a")[1]] == ["one", "out 2"]

    # Both filters must hold; a filter that keeps nothing is CHECK-BDD-EMPTY, a bad one is a usage error.
    assert [name for name, _ in names("--tags", "@db", "--only", "tw")[1]] == ["two"]
    status, _, report = names("--tags", "@missing")
    assert (status, report["files"][-1]["error"]["code"]) == (1, "CHECK-BDD-EMPTY")
    # A `not` before a `not` cancels it, and any white space separates the words.
    assert names("--tags", "not not @fast")[1] == [("one", "passed")]
    assert names("--tags", "@fast\u00a0or\u2003@b")[1] == names("--tags", "@fast or @b")[1]
    # A bad expression is a usage error at the arguments, before anything is compiled.
    for expression in ("not", "@a @b", "(@a)", "\u00a0"):
        status, _, report = names("--tags", expression)
        assert (status, report["files"][-1]["error"]["code"]) == (2, "RUNTIME-BDD-USAGE"), expression
        assert report["files"][-1]["error"]["file"] == "<arguments>"
    status, _, report = names("--tags", "@a", "--tags", "@b")
    assert (status, report["files"][-1]["error"]["code"]) == (2, "RUNTIME-BDD-USAGE")

    only_skipped = bdd.agentica_test(feature, "--steps", steps, "--tags", "@db and not @slow")
    assert (only_skipped.code, only_skipped.stderr) == (0, "")
    assert only_skipped.stdout == ("SKIP Tagged / three\n  needs a database\n"
                                   "0 passed, 0 failed, 1 skipped, 0 not executed, 0 file errors\n")
    ai = bdd.agentica_test("--ai", feature, "--steps", steps, "--tags", "@db and not @slow")
    assert ai.stdout.splitlines()[0] == "SKIP Tagged / three | needs a database"


def test_a_background_step_can_skip_every_scenario_and_a_reason_shows_on_one_line(bdd):
    directory = bdd.suite({"bg.feature": BACKGROUND, "steps.agc": SKIPPING})
    path = joined(directory, "bg.feature")
    status, report = bdd.json_test(path, "--steps", joined(directory, "steps.agc"))
    # Every scenario is skipped at the Background step: the run still passes, with nothing passed.
    assert (status, report["passed"], report["skipped"], report["ok"]) == (0, 0, 2, True)
    first = report_cases(report)[0]
    assert [step["status"] for step in first["steps"]] == ["skipped", "not_executed"]
    assert first["reason"] == "no database\nat all"
    result = bdd.agentica_test(path, "--steps", joined(directory, "steps.agc"))
    assert result.stdout.splitlines()[:2] == ["SKIP Background skip / first", "  no database at all"]
    ai = bdd.agentica_test("--ai", path, "--steps", joined(directory, "steps.agc"))
    assert ai.stdout.splitlines()[0] == "SKIP Background skip / first | no database at all"


def test_tags_leave_out_unit_test_files(bdd):
    directory = bdd.suite({"t.feature": TAGGED, "steps.agc": SKIPPING, "adds_test.agc": ADDS_TEST})
    steps = joined(directory, "steps.agc")
    _, everything = bdd.json_test(directory, "--steps", steps)
    _, tagged = bdd.json_test(directory, "--steps", steps, "--tags", "@fast")
    assert [file["kind"] for file in everything["files"]] == ["tests", "feature"]
    assert [file["kind"] for file in tagged["files"]] == ["feature"]


def test_a_report_of_several_mib_arrives_whole(bdd):
    # The runner is a captured child, and a captured stream keeps 1 MiB: the report travels in a file instead.
    names = ["case %d %s" % (number, "x" * 40000) for number in range(40)]
    tests = ",\n".join('    Test.test("%s") do\n      Test.eq(1, 1)\n    end' % name for name in names)
    directory = bdd.suite({"big_test.agc": "def main() -> Void\n  Test.run([\n%s,\n  ])\nend\n" % tests})
    result = bdd.agentica_test("--json", directory)
    assert (result.code, result.stderr) == (0, "")
    assert len(result.stdout) > 1048576 + 400000
    report = result.json()
    assert [item["name"] for item in report_cases(report)] == names


def test_the_temporary_directory_is_tmpdir_when_it_is_a_folder_else_a_system_one(bdd):
    scratch = bdd.make_suite({"file": ""}, "agentica-bdd-tmpdir-")
    os.mkdir(scratch / "empty")
    for given in (scratch / "file", scratch / "missing", ""):
        result = bdd.agentica_test("--json", scratch / "empty", env={"TMPDIR": given}, cwd=scratch)
        assert (result.code, result.json()["files"][0]["error"]["code"]) == (1, "CHECK-BDD-EMPTY"), str(given)
    assert sorted(os.listdir(scratch)) == ["empty", "file"]


@contextlib.contextmanager
def held_lock(path):
    """The file at `path` with an exclusive lock that this process holds while the block runs."""
    with open(path, "r+b") as handle:
        if os.name == "nt":
            import msvcrt
            msvcrt.locking(handle.fileno(), msvcrt.LK_NBLCK, 1)
        else:
            import fcntl
            fcntl.flock(handle, fcntl.LOCK_EX | fcntl.LOCK_NB)
        yield


def test_a_run_removes_the_folder_of_an_ended_run_and_leaves_the_folder_of_a_live_one(bdd):
    """The sweep of the run directories in the private TMPDIR of the case: a folder with a free `lock` goes (it is old,
    which Windows asks for), a folder whose `lock` another process holds stays."""
    scratch = bdd.make_suite({"c_test.agc": ADDS_TEST}, "agentica-bdd-sweep-")
    temporary = scratch / "tmp"
    temporary.mkdir()
    ended, live = temporary / "agentica-bdd-0123456789abcdef", temporary / "agentica-bdd-fedcba9876543210"
    for folder in (ended, live):
        folder.mkdir()
        (folder / "lock").write_text("x")
        old = time.time() - 3600
        os.utime(folder, (old, old))
    # On Windows a folder younger than a minute is left alone even when its lock is free (WINDOWS_MIN_AGE_SECONDS).
    young = temporary / "agentica-bdd-00112233445566778899aabbccddeeff"
    young.mkdir()
    (young / "lock").write_text("x")
    # A link to a folder that holds a free lock, and a hexadecimal name with no lock in it, are not run folders: they
    # stay, and nothing behind the link is touched.
    outside = scratch / "outside"
    outside.mkdir()
    (outside / "lock").write_text("keep")
    linked = temporary / "agentica-bdd-aaaaaaaaaaaaaaaa"
    # Windows needs the right to make symbolic links (Developer Mode or an administrator), as test_filesystem.py does.
    os.symlink(outside, linked, target_is_directory=True)
    malformed = temporary / "agentica-bdd-00ff"
    malformed.mkdir()
    os.utime(malformed, (old, old))
    with held_lock(live / "lock"):
        status, report = bdd.json_test(scratch / "c_test.agc", env={"TMPDIR": temporary})
    assert (status, report["passed"]) == (0, 1)
    assert sorted(os.listdir(temporary)) == sorted(
        [live.name, linked.name, malformed.name] + ([young.name] if os.name == "nt" else []))
    assert (outside / "lock").read_text() == "keep"


not_wine = skip_if(UNDER_WINE, SKIP_HARNESS,
                   "Wine runs the Windows binary, which starts no shell script, node or stand-in built for Linux")


def fake_binary(directory, script):
    """The stand-in for the binary that `agentica test` starts again, and the environment it needs: when it is asked to
    run the runner it prints the given stderr lines and ends with status 3.

    A #!/bin/sh script that runs the real binary for anything else, on POSIX systems. The VM starts only .exe and .com
    files on Windows, so there it is a copy of node.exe (which needs nothing beside it; a hard link when the system
    allows it) with a script that NODE_OPTIONS preloads. The driver starts it only for the runner, so it does not
    start the real binary for anything else."""
    if os.name != "nt":
        path = os.path.join(directory, "agentica.sh")
        with open(path, "w") as binary_script:
            binary_script.write("#!/bin/sh\ncase \"$*\" in\n*runner.agcb*)\n"
                                + "".join("  echo '%s' >&2\n" % line for line in script)
                                + "  exit 3 ;;\nesac\nexec '%s' \"$@\"\n" % binary())
        os.chmod(path, 0o700)
        return path, {}
    fake = Path(directory) / "agentica-fake.exe"
    node = tool("node")
    try:
        os.link(node, fake)
    except OSError:
        shutil.copy(node, fake)
    preload = Path(directory) / "fake-runner.js"
    preload.write_text("const fs = require('fs');\nfs.writeSync(2, %s.join('\\n') + '\\n');\nprocess.exit(3);\n"
                       % json.dumps(script), encoding="utf-8")
    return str(fake), {"NODE_OPTIONS": '--require "%s"' % preload.as_posix()}


@not_wine
def test_a_program_under_test_is_compiled_once_and_every_scenario_starts_its_bytecode(bdd):
    """Each scenario starts the program with `agentica run -- BYTECODE`; one `agentica compile` per run made it (#1458),
    also for scenarios that start at once.
    A program that does not compile still starts through the front end, which prints its diagnostic. A C stand-in for
    the binary logs how it is started (tests/fixtures/bdd_logged_binary.c), so the case runs on every system."""
    steps = 'Given the Agentica program "%s"\nWhen I close stdin\nThen I receive the line "hi" within 5000 milliseconds\n'
    broken = 'Given the Agentica program "broken.agc"\nThen the program exits with code 1 within 5000 milliseconds\n'
    scenarios = "".join("Scenario: s%d\n%s" % (n, steps % "hello.agc") for n in range(3))
    directory = bdd.suite({
        "hello.agc": 'def main() -> Void\n  puts("hi")\nend\n',
        "broken.agc": 'def main() -> Void\n  puts(1 + "a")\nend\n',
        "a.feature": "Feature: A\n" + scenarios + "Scenario: b1\n" + broken + "Scenario: b2\n" + broken})
    log = directory / "starts"
    log.mkdir()
    stand_in = directory / ("agentica-logged.exe" if os.name == "nt" else "agentica-logged")
    built = run([tool("gcc" if os.name == "nt" else "cc"), "-o", str(stand_in),
                 str(TESTS / "fixtures" / "bdd_logged_binary.c"), "-DLOGGED_REAL=%s" % json.dumps(str(binary())),
                 "-DLOGGED_LOG=%s" % json.dumps(str(log))])
    assert built.code == 0, built
    status, report = bdd.json_test("--jobs", "4", directory, binary_path=str(stand_in))
    assert (status, report["passed"]) == (0, 5), report
    entries = sorted(log.iterdir())
    starts = [entry.read_text(encoding="utf-8").rstrip("\n").split("\t") for entry in entries]
    # Time, process and file names of each start. A second compile: a `run` of KEY.agcb.PID-N means that a rename
    # failed, and compiles that started together mean that the lock did not hold.
    trace = "\n" + "\n".join(" ".join([entry.name, *(Path(word).name for word in words)])
                             for entry, words in zip(entries, starts))

    def kinds(source):
        return ["compile" if words[0] == "compile" else "front end"
                for words in starts if source in (Path(word).name for word in words)]

    assert kinds("hello.agc") == ["compile"], trace
    runs = [words for words in starts if words[0] == "run" and words[-1].endswith(".agcb") and "--source-root" in words]
    roots = [os.path.normcase(os.path.realpath(words[words.index("--source-root") + 1])) for words in runs]
    assert roots == [os.path.normcase(str(directory))] * 3, trace
    # The broken program: one compile that fails, then the front end for each of its two scenarios.
    assert kinds("broken.agc") == ["compile", "front end", "front end"], trace


@not_wine
def test_a_crashed_runner_is_reported_with_the_error_not_the_last_stack_frame(bdd):
    directory = bdd.suite({"a.feature": "Feature: A\nScenario: a\nThen 1 is fine\n"})
    fake, env = fake_binary(directory, [
        "runner.agc:2:13 error[RUNTIME-INDEX-OUT-OF-RANGE]",
        "index 5 is outside a list of length 3",
        "  = stack, innermost first:",
        "    main at runner.agc:11:8"])
    result = bdd.agentica_test("--json", os.path.join(directory, "a.feature"), binary_path=fake, env=env)
    assert result.code == 2
    error = result.json()["files"][0]["error"]
    assert error["code"] == "RUNTIME-BDD-INFRA"
    assert re.search("RUNTIME-INDEX-OUT-OF-RANGE", error["message"])


@not_wine
def test_the_infrastructure_message_names_the_runners_final_diagnostic_not_an_earlier_task_crash(bdd):
    directory = bdd.suite({"a.feature": "Feature: A\nScenario: a\nThen 1 is fine\n"})
    fake, env = fake_binary(directory, [
        "runner.agc:5:9 error[RUNTIME-DIVISION-BY-ZERO] in a task",
        "division by zero",
        "runner.agc:2:13 error[RUNTIME-INDEX-OUT-OF-RANGE]",
        "index 5 is outside a list of length 3",
        "  = stack, innermost first:"])
    result = bdd.agentica_test("--json", os.path.join(directory, "a.feature"), binary_path=fake, env=env)
    assert result.code == 2
    message = file_error(result.json())["message"]
    assert re.search("RUNTIME-INDEX-OUT-OF-RANGE", message)
    assert not re.search("DIVISION-BY-ZERO", message)


# A scenario that writes its own mark and waits for the other's, so it can pass only while the other file runs too.
MEETING_STEPS = steps_program(
    'def meet(ctx: BDD.Context, args: List[String]) -> BDD.Context\n'
    '  _ = File.write_text(args[0], "here")\n'
    '  waited = 0\n'
    '  while not File.stat(args[1]).ok? and waited < 10000\n'
    '    Task.sleep(20)\n'
    '    waited += 20\n'
    '  end\n'
    '  return BDD.assert(ctx, File.stat(args[1]).ok?, "the other file did not run at the same time")\n'
    'end\n',
    main_running(
        'BDD.step("{string} meets {string}", &meet)',
        'BDD.step("I linger {int} ms") do |ctx, args|\n      Task.sleep(args[0].to_i!)\n      ctx\n    end'))


def test_jobs_run_the_files_at_the_same_time_and_the_report_keeps_the_order_of_the_files(bdd):
    directory = bdd.suite({})
    marks = [(directory / name).as_posix() for name in ("a.mark", "b.mark")]

    def feature(name, mine, other, linger):
        return ("Feature: %s\n@meet\nScenario: %s\nWhen \"%s\" meets \"%s\"\nAnd I linger %d ms\n"
                % (name, name, mine, other, linger))

    # `a` ends after `b`: with the files in the order they end, the report would list b first.
    write_files(directory, {"a.feature": feature("a", marks[0], marks[1], 400),
                            "b.feature": feature("b", marks[1], marks[0], 0)})
    steps = directory / "steps.agc"
    steps.write_text(MEETING_STEPS, encoding="utf-8")
    # --tags adds the tags line before the jobs line of the config.
    status, report = bdd.json_test(directory, "--steps", steps, "--jobs", "2", "--tags", "@meet")
    assert status == 0
    assert [(item["name"], item["status"]) for item in report_cases(report)] == [("a", "passed"), ("b", "passed")]


def test_jobs_spread_the_scenarios_of_one_file_and_the_report_keeps_their_order(bdd):
    directory = bdd.suite({})
    marks = [(directory / name).as_posix() for name in ("a.mark", "b.mark", "c.mark", "d.mark")]
    # One file: two scenarios that meet each other, a failing one between them and the rows of an outline, which
    # meet each other too. With the file as one job they would wait for each other until the step gives up. `a`
    # ends last: in the order the scenarios end, the report would list it after `b`.
    feature = ("Feature: one file\n"
               "Scenario: a\nWhen \"%s\" meets \"%s\"\nAnd I linger 400 ms\n\n"
               "Scenario: b\nWhen \"%s\" meets \"%s\"\n\n"
               "Scenario: broken\nWhen nothing matches this step\n\n"
               "Scenario Outline: row <n>\nWhen \"<mine>\" meets \"<other>\"\n\n"
               "Examples:\n| n | mine | other |\n| 1 | %s | %s |\n| 2 | %s | %s |\n"
               % (marks[0], marks[1], marks[1], marks[0], marks[2], marks[3], marks[3], marks[2]))
    write_files(directory, {"one.feature": feature})
    steps = directory / "steps.agc"
    steps.write_text(MEETING_STEPS, encoding="utf-8")
    status, report = bdd.json_test(directory, "--steps", steps, "--jobs", "2")
    assert status == 1
    # An outline row's name ends with its values in parentheses.
    assert [(item["name"].split(" (")[0], item["status"]) for item in report_cases(report)] == [
        ("a", "passed"), ("b", "passed"), ("broken", "failed"), ("row 1", "passed"), ("row 2", "passed")]
    assert [file["path"] for file in report["files"]] == [(directory / "one.feature").as_posix()]


# Six scenarios that write their pid and wait until `cores` workers have written theirs, so the run needs that many
# workers, and one worker more would show as one pid more.
def pids_of_a_run(bdd, command, workers):
    directory = bdd.suite({})
    (directory / "pids").mkdir()
    steps = steps_program(
        'def gather(ctx: BDD.Context, _args: List[String]) -> BDD.Context\n'
        '  File.write_text("pids/#{System.pid()}", "here").unwrap!\n'
        '  waited = 0\n'
        '  while Dir.list("pids").unwrap!.size < %d and waited < 20000\n'
        '    Task.sleep(10)\n'
        '    waited += 10\n'
        '  end\n'
        '  BDD.assert(ctx, waited < 20000, "too few workers")\n'
        'end\n' % workers,
        main_running('BDD.step("the workers gather", &gather)'))
    write_files(directory, {"steps.agc": steps, "a.feature": "Feature: A\n" + "".join(
        "Scenario: s%d\nThen the workers gather\n" % n for n in range(6))})
    result = run(command("--json", "test", "a.feature"), cwd=directory,
                 env=vm_environment({"TMPDIR": tempfile.mkdtemp(prefix="agentica-bdd-run-tmp-", dir=bdd.tmp_path)}))
    assert result.code == 0, result
    return len(list((directory / "pids").iterdir()))


@pytest.mark.parametrize("cores, workers", [(1, 1), (3, 3), (64, 4)])
def test_without_jobs_a_run_takes_the_cores_and_at_most_four(bdd, cores, workers):
    assert pids_of_a_run(bdd, lambda *words: front_end_command(binary(), *words, cores=cores), workers) == workers


def test_the_binary_gives_the_cores_of_the_process_to_the_default_jobs(bdd):
    # The schedulers of a plain run are the cores as the binary counts them (affinity and the quota of a container).
    hello = bdd.suite({"hello.agc": "def main() -> Void\nend\n"}) / "hello.agc"
    traced = run(cli() + [hello], env=vm_environment({"AGENTICA_VM_TRACE": "sched", "AGENTICA_SCHEDULERS": None}))
    counts = re.findall(r"sched run schedulers=(\d+)$", traced.stderr, re.M)
    if not counts:
        skip(SKIP_BUILD, "the VM was built with TRACE=0")
    workers = min(int(counts[-1]), 4)
    assert pids_of_a_run(bdd, lambda *words: [*cli(), *words], workers) == workers


def test_the_report_is_the_same_with_one_job_and_with_four(bdd):
    steps = steps_program(
        'def set_up(feature: BDD.Feature) -> Result[JSON.Value]\n'
        '  return error("no server") if feature.name == "Unset"\n\n'
        '  ok(JSON.null())\n'
        'end\n\n'
        'def tear_down(_feature: BDD.Feature, _state: JSON.Value) -> Result[Void] = ok()\n',
        'def main() -> Void\n'
        '  BDD.run([\n'
        '    BDD.step("{int} is one") do |ctx, args| BDD.assert(ctx, args[0] == "1", "it is #{args[0]}") end,\n'
        '    BDD.step("I divide by {int}") do |ctx, args|\n'
        '      _ = 1 / args[0].to_i!\n'
        '      ctx\n'
        '    end,\n'
        '  ], hooks: some(BDD.Hooks(before_all: &set_up, after_all: &tear_down)))\n'
        'end\n')
    mixed = ("Feature: Mixed\nScenario: passes\nThen 1 is one\nScenario: crashes\nWhen I divide by 0\nThen 1 is one\n"
             "Scenario: unknown\nThen nothing matches this\n"
             "Scenario Outline: row\nThen <n> is one\nExamples:\n| n |\n| 1 |\n| 2 |\n")
    unset = "Feature: Unset\n" + "".join("Scenario: u%d\nThen 1 is one\n" % n for n in range(4))
    directory = bdd.suite({
        "steps.agc": steps, "mixed.feature": mixed, "unset.feature": unset + "Scenario: u4\nThen nothing matches this\n",
        "broken_test.agc": "def test_x() -> Result[Void]\n  1 + \"a\"\nend\n",
        "crash_test.agc": 'def test_a() -> Result[Void]\n  puts("last words")\n  System.exit(3)\n  ok()\nend\n\n'
                          "def test_b() -> Result[Void]\n  ok()\nend\n",
        "fails_test.agc": 'def test_a() -> Result[Void]\n  puts("of a")\n  Test.eq(1, 2)\nend\n\n'
                          'def test_b() -> Result[Void]\n  puts("of b")\n  Test.eq(Random.int(0, 1000000), -1)\nend\n',
        "passes_test.agc": QUICK})

    def outcome(*options):
        text = run(cli() + ["--seed", "7", "test", *options, "."], cwd=directory, env=vm_environment())
        report = run(cli() + ["--json", "--seed", "7", "test", *options, "."], cwd=directory, env=vm_environment())
        assert text.stderr + report.stderr == ""
        return text.code, text.stdout, report.code, without_chance(report.json())

    for more in ([], ["--isolate"]):
        one = outcome("--jobs", "1", *more)
        assert outcome("--jobs", "4", *more) == one
        assert outcome(*more) == one
        counts = {key: one[3][key] for key in ("passed", "failed", "not_executed", "file_errors")}
        failed, idle = (11, 1) if more else (7, 5)
        assert counts == {"passed": 3, "failed": failed, "not_executed": idle, "file_errors": 1}, one[1]


# The sleep is longer than the 150 ms the test asserts: the parent's Time.monotonic_ms can read a coarse clock
# (vm/numbers.c), so across two processes its interval can come out a few milliseconds short of the child's sleep.
SLEEPS = 'def test_sleeps() -> Result[Void]\n  Task.sleep(200)\n  return Test.assert(true, "x")\nend\n'
QUICK = 'def test_quick() -> Result[Void]\n  return Test.assert(true, "x")\nend\n'


def test_timing_adds_the_time_of_each_file_and_the_slowest_scenarios_and_json_always_has_it(bdd):
    directory = bdd.suite({"slow_test.agc": SLEEPS, "quick_test.agc": QUICK})
    slow, quick = (directory / "slow_test.agc").as_posix(), (directory / "quick_test.agc").as_posix()
    plain = bdd.agentica_test(slow, quick)
    assert (plain.code, plain.stderr) == (0, "")
    assert "timing:" not in plain.stdout
    for style in ([], ["--ai"]):
        result = bdd.agentica_test(*style, "--timing", slow, quick)
        shown = result.stdout
        assert (result.code, result.stderr) == (0, ""), shown
        lines = result.stdout.splitlines()
        # The report, then the timing block, then the totals line.
        assert lines[-1] == "2 passed, 0 failed, 0 skipped, 0 not executed, 0 file errors", shown
        starts = [at for at, line in enumerate(lines) if line.startswith("timing: ")]
        assert len(starts) == 1, shown
        block = lines[starts[0]:-1]
        shown = "\n".join(block)
        timing = re.fullmatch(r"timing: (\d+) ms", block[0])
        assert timing and len(block) == 6 and block[3] == "slowest scenarios:", shown
        files = [re.fullmatch(r"  (\d+) ms of scenarios (\S+) \(1 scenario\)", line) for line in block[1:3]]
        # The files are in the order of discovery: sorted by path.
        assert [found and found.group(2) for found in files] == [quick, slow], shown
        assert int(files[1].group(1)) >= 150 and int(timing.group(1)) >= 150, shown
        # The slowest first: sleeps before quick. The start of a file's child is in no test's time (#1276).
        slowest = [re.fullmatch(r"  (\d+) ms (\S+) / (\w+(?: \w+)*)", line) for line in block[4:]]
        assert all(slowest), shown
        times = [int(found.group(1)) for found in slowest]
        assert times == sorted(times, reverse=True), shown
        listed = [(found.group(3), found.group(2)) for found in slowest]
        assert listed == [("sleeps", slow), ("quick", quick)], shown
        assert times[0] >= 150, shown
    # --timing changes nothing in the JSON report (and prints no timing text there), which has the durations either way.
    status, report = bdd.json_test("--timing", slow, quick)
    assert status == 0
    assert max(file["duration_ms"] for file in report["files"]) >= 150
    assert report["duration_ms"] >= 150
    status, report = bdd.json_test(slow, quick)
    assert max(file["duration_ms"] for file in report["files"]) >= 150


def test_timing_with_jobs_shows_the_time_of_the_run_not_the_sum_of_the_files(bdd):
    names = ["a_test.agc", "b_test.agc", "c_test.agc", "d_test.agc"]
    sleeper = 'def test_sleeps() -> Result[Void]\n  Task.sleep(500)\n  return Test.assert(true, "x")\nend\n'
    directory = bdd.suite({name: sleeper for name in names})
    paths = [(directory / name).as_posix() for name in names]
    result = bdd.agentica_test("--timing", "--jobs", "4", *paths)
    assert (result.code, result.stderr) == (0, "")
    lines = result.stdout.splitlines()
    total = int(re.fullmatch(r"timing: (\d+) ms", next(line for line in lines if line.startswith("timing: "))).group(1))
    files = [int(found.group(1)) for found in (re.match(r"  (\d+) ms of scenarios ", line) for line in lines) if found]
    assert len(files) == 4 and min(files) >= 400
    # The files overlap: the run is no less than one file and well under the sum of the files (loose, for a loaded host).
    assert 400 <= total < sum(files) - 250
    status, report = bdd.json_test("--jobs", "4", *paths)
    assert status == 0
    assert 400 <= report["duration_ms"] < sum(file["duration_ms"] for file in report["files"]) - 250
