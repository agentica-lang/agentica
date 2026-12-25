"""`agentica test` on *_test.agc files.

Each case runs the CLI as a child on the fixtures of tests/fixtures/unit/ and compares the JSON report, or the text
and --ai formats. The report of a hung test waits for a short --test-timeout-ms.
"""
import sys
import tempfile
import time
from pathlib import Path

from tests.agentica_test import (FIXTURES, TARGET_OS, TESTS, Pid, TestCase, cli, host_only, kill_process,
                                 report_cases, run, scaled, slow, vm_environment)

UNIT = FIXTURES / "unit"
STD_TESTS = str(TESTS / "std")
HANDLERS = str(TESTS / "bdd" / "handlers.agc")
MEBIBYTE_REPORT_LIMIT = 65536


def fixture(name):
    return str(UNIT / name)


def field(item, key):
    problem = item["error"]
    return problem.get(key) if isinstance(problem, dict) else None


def start_line(problem):
    return problem["range"]["start"]["line"]


def file_codes(report):
    """[(kind, code of the file's error or None)] in file order."""
    return [(file["kind"], file["error"]["code"] if isinstance(file["error"], dict) else None)
            for file in report["files"]]


def statuses(report):
    return [item["status"] for item in report_cases(report)]


def processes_mentioning(directory):
    """The pids of the processes whose command line holds the folder name."""
    needle = str(directory).encode()
    found = []
    for entry in Path("/proc").iterdir():
        if entry.name.isdigit():
            try:
                if needle in (entry / "cmdline").read_bytes():
                    found.append(entry.name)
            except OSError:
                continue
    return found


class UnitTest(TestCase):
    def agentica_test(self, *arguments, cwd=None, env=None, flags=()):
        """`agentica [flags] test ARGUMENTS`; returns Result(code, stdout, stderr)."""
        return run(cli() + [*flags, "test", *arguments], cwd=cwd, env=vm_environment(env))

    def json_test(self, *arguments, cwd=None, env=None):
        """Returns (exit code, parsed report); stderr must stay empty."""
        result = self.agentica_test("--json", *arguments, cwd=cwd, env=env)
        self.assertEqual(result.stderr, "")
        return result.code, result.json()

    def test_a_test_file_reports_each_outcome_with_captured_output_only_for_failed_tests(self):
        status, report = self.json_test(fixture("outcomes_test.agc"))
        self.assertEqual(status, 1)
        results = report_cases(report)
        self.assertEqual(statuses(report), ["passed", "failed", "failed", "failed", "passed", "failed", "failed", "passed"])
        self.assertEqual([field(item, "code") for item in results], [
            None, "RUNTIME-TEST-ASSERTION", "RUNTIME-TEST-ERROR", "RUNTIME-DIVISION-BY-ZERO", None,
            "RUNTIME-TEST-PENDING-TASKS", "RUNTIME-TASK-CRASHED", None])
        compared = results[1]
        self.assertEqual([field(compared, "expected"), field(compared, "actual")], ['"c"', '"a\\"b"'])
        self.assertEqual(start_line(compared["error"]), 19)
        self.assertEqual(start_line(results[3]["error"]), 2)
        self.assertEqual([frame["function"] for frame in results[3]["error"]["stack"]], ["divide", "block"])
        self.assertNotIn("stack", compared["error"])
        self.assertEqual(compared["output"], 'first line\n\x1eagentica-bdd {"event":"pass"}')
        self.assertEqual([results[index]["output"] for index in (0, 2, 3)], ["", "", ""])
        self.assertEqual(report["files"][0]["kind"], "tests")
        self.assertEqual((report["passed"], report["failed"], report["not_executed"]), (3, 5, 0))
        plain = self.agentica_test(fixture("outcomes_test.agc")).stdout
        self.assertIn(':19:7 [RUNTIME-TEST-ASSERTION] values are not equal; expected "c"; actual "a\\"b"\n  first line\n',
                      plain)
        self.assertNotIn("quiet when passing", plain)
        self.assertIn("[RUNTIME-DIVISION-BY-ZERO] division by zero\n  stack, innermost first:\n    divide at ", plain)
        ai = self.agentica_test("--ai", fixture("outcomes_test.agc")).stdout
        self.assertIn('actual "a\\"b" | output "first line\\n\\u001Eagentica-bdd ', ai)
        self.assertRegex(ai, r"\[RUNTIME-DIVISION-BY-ZERO\] division by zero \| stack divide at [^;]*:2:13; block at ")

    def test_format_progress_and_failures_leave_out_the_passes_and_keep_the_order_and_totals(self):
        files = [fixture("outcomes_test.agc"), fixture("mixed/fine_test.agc")]
        seeded = ("--seed", "7")
        documentation = self.agentica_test(*files, flags=seeded)
        self.assertEqual(documentation.code, 1)
        named = self.agentica_test("--format", "documentation", *files, flags=seeded)
        self.assertEqual(named.stdout, documentation.stdout)
        # split("\n"), not splitlines(): the output of a test may hold a record separator (\x1e), which splitlines splits.
        lines = documentation.stdout.rstrip("\n").split("\n")
        totals = lines[-1]
        failed = [line for line in lines if line.startswith("FAIL ")]
        self.assertEqual(len(failed), 5)
        self.assertTrue(any(line.startswith("PASS ") for line in lines))
        # The failures in full: the FAIL lines with what follows them, as the default report shows them.
        details = "\n".join(line for line in lines[:-1] if not line.startswith("PASS "))
        for jobs in ("1", "4"):
            failures = self.agentica_test("--format", "failures", "--jobs", jobs, *files, flags=seeded)
            self.assertEqual((failures.code, failures.stdout), (1, "%s\n%s\n" % (details, totals)), jobs)
            # --timing keeps its block just before the totals.
            timed = self.agentica_test("--format", "failures", "--timing", "--jobs", jobs, *files, flags=seeded)
            timed_lines = timed.stdout.rstrip("\n").split("\n")
            self.assertTrue(timed.stdout.startswith(details + "\ntiming: "), jobs)
            self.assertEqual(timed_lines[-1], totals)
            progress = self.agentica_test("--format", "progress", "--jobs", jobs, *files, flags=seeded)
            # The report's order: mixed/fine_test.agc, then the eight tests of outcomes_test.agc.
            self.assertEqual((progress.code, progress.stdout), (1, "..FFF.FF.\n%s\n%s\n" % (details, totals)), jobs)
            self.assertNotIn("quiet when passing", progress.stdout + failures.stdout)
        # A file that fails as a whole is E, and a feature's scenarios have their marks too.
        whole = [fixture("mixed"), fixture("lists/norun_test.agc")]
        lines = self.agentica_test(*whole, flags=seeded).stdout.rstrip("\n").split("\n")
        details = "\n".join(line for line in lines if not line.startswith("PASS "))
        progress = self.agentica_test("--format", "progress", *whole, flags=seeded)
        self.assertEqual(progress.stdout, "EE.F\n%s\n" % details)
        passing = self.agentica_test("--format", "progress", fixture("mixed/fine_test.agc"), flags=seeded)
        self.assertEqual((passing.code, passing.stdout.split("\n")[0]), (0, "."))
        # --json is the machine report: a valid --format changes nothing in it; a bad name is still a usage error.
        _status, report = self.json_test("--format", "progress", *files)
        self.assertEqual(statuses(report), statuses(self.json_test(*files)[1]))
        self.assertEqual(self.json_test("--format", "dots", *files)[0], 2)
        for words in (["--format", "dots"], ["--format"], ["--format", "progress", "--format", "failures"]):
            usage = self.agentica_test(*words, *files, flags=seeded)
            self.assertEqual(usage.code, 2, words)

    def test_test_skip_ends_a_test_as_skipped_with_its_reason_counted_apart_from_passed(self):
        skips = fixture("skips_test.agc")
        status, report = self.json_test(skips)
        self.assertEqual(status, 1)
        results = report_cases(report)
        self.assertEqual(statuses(report), ["passed", "skipped", "skipped", "failed", "skipped", "failed", "failed",
                                            "failed", "failed", "failed"])
        self.assertEqual([results[index]["reason"] for index in (1, 2, 4)],
                         ["no NeuronCore\non this machine", "", "checked"])
        # A skip never hides a failure: one before it, one after a skip whose result was dropped, or tasks left running.
        # Only the very error the skip returned ends the test as skipped, not another one of its kind.
        self.assertEqual([field(results[index], "code") for index in (3, 5, 6, 7, 8, 9)], [
            "RUNTIME-TEST-ASSERTION", "RUNTIME-TEST-ASSERTION", "RUNTIME-TEST-ERROR", "RUNTIME-TEST-ASSERTION",
            "RUNTIME-TEST-PENDING-TASKS", "RUNTIME-TEST-ERROR"])
        self.assertEqual((report["passed"], report["failed"], report["skipped"]), (1, 6, 3))
        plain = self.agentica_test("--only", "skips", skips)
        self.assertEqual(plain.code, 0, plain.stdout)
        # The file as the report names it, which Windows writes its own way.
        self.assertRegex(plain.stdout, r"(?m)^SKIP \S*skips_test\.agc / skips on this machine\r?\n  no NeuronCore on this machine\r?$")
        self.assertIn("0 passed, 0 failed, 3 skipped, 0 not executed, 0 file errors", plain.stdout)
        self.assertNotIn("not shown for a skip", plain.stdout)

    def test_a_skip_holds_when_the_test_task_allocates_in_young_chunks(self):
        # The skip is known by the address of its error, which must be the same when the test returns it: with young
        # chunks (vm/nursery.c) the error leaves them at the skip, not at the return.
        source = ("def churn(n: Int) -> Int\n  t = 0\n  for i in 0...n\n    t += \"junk-#{i}-pad\".size\n  end\n"
                  "  t\nend\n\ndef test_skips_after_work() -> Result[Void]\n  _ = churn(5000)\n  Task.sleep(0)\n"
                  "  return Test.skip(\"not here\") if churn(10) > 0\n\n  Test.eq(1, 1)\nend\n")
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder) / "young_skip_test.agc"
            path.write_text(source, encoding="utf-8")
            for mode in ("off", "all") + (() if TARGET_OS == "windows" else ("check",)):
                result = run(cli() + ["test", str(path)], env=vm_environment({"AGENTICA_GC_YOUNG": mode}))
                self.assertEqual(result.code, 0, (mode, result.stdout))
                self.assertIn("0 passed, 0 failed, 1 skipped", result.stdout, mode)

    def test_an_assertion_message_writes_a_re_exported_builtin_type_as_a_program_does(self):
        # HTTP.Header and Logger.Level are the builtin types HttpWire.Header and LogRegistry.Level, which std/http and
        # std/logger re-export: the expected and actual values of Test.eq show the names the program wrote.
        directory = self.make_temp_dir("agentica-unit-").resolve()
        path = directory / "written_test.agc"
        path.write_text(
            'import HTTP from "std/http"\nimport Logger from "std/logger"\n\n'
            "def test_header() -> Result[Void]\n"
            '  Test.eq(HTTP.Header(name: "a", value: "b"), HTTP.Header(name: "a", value: "c"))\nend\n\n'
            "def test_level() -> Result[Void]\n  Test.eq(Logger.Level.Info, Logger.Level.Error)\nend\n",
            encoding="utf-8")
        status, report = self.json_test(str(path))
        self.assertEqual(status, 1)
        self.assertEqual([[field(item, "expected"), field(item, "actual")] for item in report_cases(report)], [
            ['HTTP.Header(name: "a", value: "c")', 'HTTP.Header(name: "a", value: "b")'],
            ["Logger.Level.Error", "Logger.Level.Info"]])

    def test_a_test_sees_its_test_file_as_the_program_name(self):
        directory = self.make_temp_dir("agentica-unit-").resolve()
        path = directory / "named_test.agc"
        path.write_text('def test_name() -> Result[Void]\n  Test.eq(System.program_name(), "%s")\nend\n'
                        % path.as_posix(), encoding="utf-8")
        status, report = self.json_test(str(path))
        self.assertEqual((status, statuses(report)), (0, ["passed"]), report)

    def test_a_file_without_main_runs_its_test_functions_in_source_order_named_after_them(self):
        status, report = self.json_test(fixture("functions_test.agc"))
        self.assertEqual(status, 1)
        results = report_cases(report)
        self.assertEqual([item["name"] for item in results], [
            "adds", "compares text", "returns an error", "crashes", "runs after a crash"])
        self.assertEqual(statuses(report), ["passed", "failed", "failed", "failed", "passed"])
        self.assertEqual([field(item, "code") for item in results], [
            None, "RUNTIME-TEST-ASSERTION", "RUNTIME-TEST-ERROR", "RUNTIME-DIVISION-BY-ZERO", None])
        # A test is reported at its def; a crash keeps the stack down to the test function.
        self.assertEqual([item["location"]["line"] for item in results], [3, 8, 13, 17, 21])
        self.assertEqual(results[1]["output"], "shown when failing")
        self.assertEqual([frame["function"] for frame in results[3]["error"]["stack"]], ["divide", "test_crashes"])
        _status, only = self.json_test("--only", "crash", fixture("functions_test.agc"))
        self.assertEqual([item["name"] for item in report_cases(only)], ["crashes", "runs after a crash"])

    def test_a_stack_cut_after_15_frames_says_how_many_frames_are_not_shown_in_the_text_and_ai_reports(self):
        plain = self.agentica_test(fixture("deep_test.agc")).stdout
        ai = self.agentica_test("--ai", fixture("deep_test.agc")).stdout

        def section(text, name):
            return [part for part in text.split("FAIL ") if "/ " + name in part][0]

        for omitted, name in [("1 frame", "one frame cut"), ("2 frames", "two frames cut")]:
            self.assertRegex(
                section(plain, name),
                r"stack, innermost first:\n(?:    (?:ping|pong) at [^\n]*\n){15}    \.\.\. %s not shown \.\.\.\n" % omitted)
            self.assertRegex(section(ai, name), r"(?:(?:ping|pong) at [^;]*; ){15}\.\.\. %s not shown \.\.\.; " % omitted)

    def test_an_exit_ends_the_files_run_and_bad_names_are_a_file_error(self):
        status, report = self.json_test(fixture("stops_test.agc"), fixture("names_test.agc"))
        self.assertEqual(status, 1)
        names = report["files"][0]
        start = names["error"]["range"]["start"]
        self.assertEqual((names["error"]["code"], start["line"], start["column"]), ("RUNTIME-TEST-NAME", 6, 5))
        stops = report_cases(report)
        self.assertEqual([item["status"] for item in stops], ["passed", "failed", "not_executed"])
        self.assertEqual(field(stops[1], "code"), "RUNTIME-BDD-PREMATURE-EXIT")
        self.assertEqual(stops[1]["output"], "going away")
        self.assertEqual(report["not_executed"], 1)

    def test_a_timeout_ends_the_files_run_and_leaves_no_process_behind(self):
        temporary = self.make_temp_dir("agentica-hangs-").resolve()
        status, report = self.json_test("--test-timeout-ms", str(scaled(1000)), fixture("hangs_test.agc"),
                                        env={"TMPDIR": temporary})
        self.assertEqual(status, 1)
        hung = report_cases(report)
        self.assertEqual([item["status"] for item in hung], ["failed", "not_executed"])
        self.assertEqual(field(hung[0], "code"), "RUNTIME-TEST-TIMEOUT")
        self.assertEqual(hung[0]["output"], "before the hang")
        # The process list is read from /proc, so only where there is one (it ran in the Linux slow tier before).
        if sys.platform.startswith("linux"):
            self.assertEqual(processes_mentioning(temporary), [])

    @host_only(TARGET_OS == "windows", "sh and spawn_group are POSIX")
    def test_a_program_left_behind_that_holds_the_streams_fails_the_file_and_hides_no_exit(self):
        directory = self.make_temp_dir("agentica-unit-").resolve()
        path, pid = directory / "left_test.agc", directory / "pid"

        def problems(ending):
            path.write_text(
                'def test_left() -> Result[Void]\n'
                '  left = Process.spawn_group("sh", ["-c", "sleep 60 & echo $! > \'%s\'"]).unwrap!\n'
                '  Process.wait(left, 30000).unwrap!\n  %s\nend\n' % (pid, ending), encoding="utf-8")
            try:
                status, report = self.json_test("--test-timeout-ms", str(scaled(3000)), path.as_posix())
            finally:
                if pid.exists():
                    kill_process(Pid(pid.read_text()))
                    pid.unlink()
            self.assertEqual(status, 1)
            return report

        self.assertEqual(file_codes(problems("ok()")), [("tests", "RUNTIME-TEST-TIMEOUT")])
        exited = report_cases(problems("System.exit(3)\n  ok()"))
        self.assertEqual([field(item, "code") for item in exited], ["RUNTIME-BDD-PREMATURE-EXIT"])

    def test_the_test_timeout_option_sets_the_limit_of_each_test(self):
        # The test waits 1.5 s: under a limit of 0.5 s it times out, under one of 10 s it passes (the default is 30 s).
        waits = fixture("waits_test.agc")
        status, report = self.json_test("--test-timeout-ms", "500", waits)
        self.assertEqual((status, [(item["status"], field(item, "code")) for item in report_cases(report)]),
                         (1, [("failed", "RUNTIME-TEST-TIMEOUT")]))
        status, report = self.json_test(waits, "--test-timeout-ms", str(scaled(10000)))
        self.assertEqual((status, [item["status"] for item in report_cases(report)]), (0, ["passed"]))
        for arguments in [["0"], ["x"], ["86400001"], ["1000", "--test-timeout-ms", "2000"], []]:
            usage_status, report = self.json_test(waits, "--test-timeout-ms", *arguments)
            self.assertEqual((usage_status, file_codes(report)), (2, [("", "RUNTIME-BDD-USAGE")]), arguments)

    def test_only_keeps_matching_tests_and_a_test_draws_the_same_values_alone_or_with_others(self):
        seed = fixture("seed_test.agc")

        def draws(number, *arguments):
            result = run(cli() + ["--seed", number, "test", "--json", *arguments], env=vm_environment())
            return [(item["name"], field(item, "actual")) for item in report_cases(result.json())]

        everything = draws("7", seed)
        alone = draws("7", "--only", "second", seed)
        self.assertEqual(alone, [everything[1]])
        self.assertNotEqual(draws("8", "--only", "second", seed), alone)
        _status, drawn = self.json_test(seed)
        self.assertIsInstance(drawn["seed"], int)
        self.assertGreaterEqual(drawn["seed"], 0)
        text = run(cli() + ["--seed", "7", "test", seed], env=vm_environment()).stdout
        self.assertTrue(text.endswith("0 passed, 2 failed, 0 skipped, 0 not executed, 0 file errors, seed 7\n"), text)
        status, none = self.json_test("--only", "nothing", seed)
        self.assertEqual((status, report_cases(none), file_codes(none)), (1, [], [("tests", None), ("", "CHECK-BDD-EMPTY")]))
        for arguments in [["--only", ""], ["--only", "a", "--only", "b"]]:
            usage_status, report = self.json_test(*arguments, seed)
            self.assertEqual((usage_status, file_codes(report)), (2, [("", "RUNTIME-BDD-USAGE")]))
        usage = run(cli() + ["--seed", "5", "test", "--json", "--only", ""], env=vm_environment())
        self.assertEqual(usage.json()["seed"], 5)

    def test_a_file_that_fails_before_its_tests_run_is_a_file_error_that_shows_what_it_printed(self):
        status, report = self.json_test(fixture("lists"))
        self.assertEqual(status, 1)
        self.assertEqual(file_codes(report), [
            ("tests", "RUNTIME-BDD-PREMATURE-EXIT"), ("tests", "RUNTIME-DIVISION-BY-ZERO"), ("tests", "RUNTIME-TEST-NAME"),
            ("tests", "RUNTIME-TEST-RUN")])
        self.assertEqual([file["output"] for file in report["files"]], ["bad config", "loading", "", "no tests here"])
        plain = self.agentica_test(fixture("lists/config_test.agc")).stdout
        self.assertIn("exited with code 3\n  bad config\n", plain)

    def test_a_test_owns_its_stdin_and_stdout_so_records_it_prints_are_plain_output(self):
        status, free = self.json_test(fixture("free_io_test.agc"))
        self.assertEqual(status, 1)
        results = report_cases(free)
        self.assertEqual([item["status"] for item in results], ["passed", "failed", "passed"])
        self.assertEqual(field(results[1], "code"), "RUNTIME-TEST-ASSERTION")
        self.assertEqual(results[1]["output"], '{"event":"pass"}\nno newline')
        self.assertEqual(file_codes(free), [("tests", None)])
        self.assertEqual(free["passed"], 2)

    def test_output_limits_are_1_mib_per_test_with_a_64_ki_tail(self):
        _status, noisy = self.json_test(fixture("noisy_test.agc"))
        items = report_cases(noisy)
        self.assertEqual([item["status"] for item in items], ["failed", "not_executed"])
        self.assertEqual(field(items[0], "code"), "RUNTIME-BDD-OUTPUT-LIMIT")
        output = items[0]["output"]
        self.assertTrue(1 <= len(output) <= MEBIBYTE_REPORT_LIMIT)
        self.assertRegex(output, r"^y+")
        _status, chatty = self.json_test(fixture("chatty_test.agc"))
        self.assertEqual([(item["status"], field(item, "code")) for item in report_cases(chatty)],
                         [("failed", "RUNTIME-BDD-OUTPUT-LIMIT"), ("not_executed", None)])
        self.assertEqual(file_codes(chatty), [("tests", None)])

    def test_test_files_and_features_share_one_report_and_test_is_a_default_path(self):
        status, report = self.json_test(fixture("mixed"), "--steps", HANDLERS)
        self.assertEqual(status, 1)
        self.assertEqual(file_codes(report), [("tests", "CHECK-TYPE-MISMATCH"), ("tests", None), ("feature", None)])
        self.assertEqual(report["passed"], 2)
        _status, only = self.json_test(fixture("mixed"), "--steps", HANDLERS, "--only", "state starts")
        self.assertEqual([item["name"] for item in report_cases(only)], ["state starts empty"])
        broken_status, broken = self.json_test(fixture("mixed"), "--steps", fixture("steps/broken_steps.agc"))
        self.assertEqual(broken_status, 1)
        self.assertEqual(file_codes(broken), [("steps", "CHECK-TYPE-MISMATCH"), ("tests", "CHECK-TYPE-MISMATCH"), ("tests", None)])
        self.assertEqual(broken["passed"], 1)
        alone_status, alone = self.json_test(fixture("mixed/fine_test.agc"), "--steps", fixture("steps/broken_steps.agc"))
        self.assertEqual((alone_status, file_codes(alone)), (1, [("steps", "CHECK-TYPE-MISMATCH"), ("tests", None)]))
        unlisted_status, _unlisted = self.json_test(fixture("mixed/fine_test.agc"), "--steps", fixture("steps/crash_steps.agc"))
        self.assertEqual(unlisted_status, 0)
        directory = self.make_temp_dir("agentica-unit-").resolve()
        (directory / "test").mkdir()
        (directory / "test" / "fine_test.agc").write_bytes((UNIT / "mixed" / "fine_test.agc").read_bytes())
        self.assertEqual(self.agentica_test(cwd=directory).code, 0)
        (directory / "test" / "fine_test.agc").unlink()
        (directory / "test").rmdir()
        _status, empty = self.json_test(cwd=directory)
        self.assertEqual(file_codes(empty), [("", "CHECK-BDD-EMPTY")])

    def test_the_start_of_the_child_is_not_in_the_time_of_the_first_test(self):
        # main sleeps before Test.run, so the run child takes 500 ms to start: the runner starts the clock of the first
        # test at the child's ready record, after that (#1276). The second test's own sleep still counts.
        directory = self.make_temp_dir("agentica-unit-").resolve()
        path = directory / "start_test.agc"
        path.write_text(
            'def main() -> Void\n  Task.sleep(500)\n  Test.run([\n'
            '    Test.test("first") do\n      Test.assert(true, "x")\n    end,\n'
            '    Test.test("second") do\n      Task.sleep(150)\n      Test.assert(true, "x")\n    end,\n'
            '  ])\nend\n', encoding="utf-8")
        status, report = self.json_test(path.as_posix())
        self.assertEqual(status, 0)
        first, second = [item["duration_ms"] for item in report_cases(report)]
        self.assertLess(first, 500)
        self.assertGreaterEqual(second, 100)

    def test_a_run_child_that_breaks_before_ready_is_a_file_error_with_its_output(self):
        # Only the run child (not the list child) does this before Test.run, so the start of the run is what breaks.
        directory = self.make_temp_dir("agentica-unit-").resolve()
        tests = '  Test.run([\n    Test.test("never") do\n      Test.assert(true, "x")\n    end,\n  ])\nend\n'
        early = '  if System.args().include?("run")\n%s  end\n'
        crash = directory / "crash_test.agc"
        crash.write_text('def main() -> Void\n' + early % (
            '    puts("setup")\n    IO.warn("on stderr")\n    puts(1 / (System.args().size - 2))\n') + tests,
            encoding="utf-8")
        record = directory / "record_test.agc"
        record.write_text('def main() -> Void\n' + early % (
            '    _ = Process.parent_send("{\\"event\\":\\"pass\\"}\\n", 5000)\n') + tests, encoding="utf-8")
        status, report = self.json_test(crash.as_posix(), record.as_posix())
        self.assertEqual(status, 2)
        self.assertEqual(file_codes(report), [("tests", "RUNTIME-DIVISION-BY-ZERO"), ("tests", "RUNTIME-BDD-INFRA")])
        self.assertEqual(report_cases(report), [])
        self.assertEqual(report["files"][0]["output"].splitlines(), ["setup", "on stderr"])

    def test_deny_flags_reach_the_test_files_and_the_programs_under_test_but_not_the_runner(self):
        # The runner still reads the folders and starts the children; the user's code runs with --deny-env, given
        # once in front of `test` and once after it.
        directory = self.make_temp_dir("agentica-unit-").resolve()
        (directory / "test").mkdir()
        (directory / "test" / "env_test.agc").write_text(
            'def main() -> Void\n  Test.run([\n    Test.test("reads HOME") do\n      Test.eq(try System.env("HOME"), "")\n'
            '    end,\n  ])\nend\n', encoding="utf-8")
        (directory / "specs").mkdir()
        (directory / "specs" / "env.agc").write_text('def main() -> Void\n  puts(System.env("HOME").ok?)\nend\n',
                                                     encoding="utf-8")
        (directory / "specs" / "env.feature").write_text(
            'Feature: env\n  Scenario: the program under test\n    Given the Agentica program "env.agc"\n'
            '    Then the program exits with code 0 within 5000 milliseconds\n    And stdout is:\n'
            '      """\n      false\n\n      """\n', encoding="utf-8")
        result = self.agentica_test("--json", "--deny-env", "test", "specs", cwd=directory, flags=["--deny-env"])
        self.assertEqual((result.code, result.stderr), (1, ""))
        report = result.json()
        failed = [item for item in report_cases(report) if item["status"] == "failed"]
        self.assertEqual([item["name"] for item in failed], ["reads HOME"])
        self.assertEqual(failed[0]["error"]["code"], "RUNTIME-TEST-ERROR")
        self.assertTrue(failed[0]["error"]["message"].startswith("denied: --deny-env"))
        self.assertEqual(report["passed"], 1)

    def heavy_project(self):
        """A folder with a test file and a feature file that each spend more than the default 2,000,000 steps."""
        directory = self.make_temp_dir("agentica-budget-").resolve()
        (directory / "test").mkdir()
        (directory / "test" / "heavy_test.agc").write_text(
            "def burn(n: Int) -> Int\n  total = 0\n  i = 0\n  while i < n\n    total += i\n    i += 1\n  end\n  total\nend\n\n"
            'def main() -> Void\n  Test.run([Test.test("heavy") do Test.eq(burn(265000) > 0, true) end])\nend\n',
            encoding="utf-8")
        (directory / "specs").mkdir()
        (directory / "specs" / "steps.agc").write_text(
            'import BDD from "std/bdd"\n\ndef burn(ctx: BDD.Context, args: List[String]) -> BDD.Context\n'
            "  total = 0\n  i = 0\n  while i < args[0].to_i!\n    total += i\n    i += 1\n  end\n"
            '  BDD.assert(ctx, total > 0, "no work")\nend\n\n'
            'def main() -> Void\n  BDD.run([BDD.step("I burn {int} loops", &burn)])\nend\n', encoding="utf-8")
        (directory / "specs" / "burn.feature").write_text(
            "Feature: burn\n\n  Scenario: heavy\n    When I burn 700000 loops\n", encoding="utf-8")
        return directory

    def test_max_steps_sets_the_budget_of_a_test_file_and_of_a_scenario_and_unlimited_removes_it(self):
        directory = self.heavy_project()
        for path in ("test", "specs"):
            for extra in ([], ["--isolate"]):
                with self.subTest(path=path, extra=extra):
                    # The default is 1,000,000: naming it changes nothing, and a smaller number fails the same way.
                    for value in (None, "1000000", "100000"):
                        arguments = [] if value is None else ["--max-steps", value]
                        _status, report = self.json_test(path, *arguments, *extra, cwd=directory)
                        self.assertEqual([field(item, "code") for item in report_cases(report)],
                                         ["RUNTIME-STEP-LIMIT"], value)
                    for value in ("5000000", "0005000000", "unlimited"):
                        status, roomy = self.json_test(path, "--max-steps", value, *extra, cwd=directory)
                        self.assertEqual((status, statuses(roomy)), (0, ["passed"]), value)
        # In front of `test` a number means the same.
        for path in ("test", "specs"):
            for value in ("5000000", "0005000000"):
                result = self.agentica_test("--json", path, cwd=directory, flags=["--max-steps", value])
                self.assertEqual((result.code, result.json()["passed"]), (0, 1), value)

    def test_max_steps_counts_the_tests_a_file_runs_so_only_lowers_the_budget(self):
        directory = self.heavy_project()
        test = directory / "test" / "heavy_test.agc"
        test.write_text(test.read_text(encoding="utf-8").replace(
            "Test.run([", 'Test.run([Test.test("light") do Test.eq(1, 1) end, Test.test("light 2") do Test.eq(2, 2) end, '),
            encoding="utf-8")
        # 3 tests + 1 give the file 4 times N (4,000,000); only `heavy` runs with --only, which leaves 2,000,000.
        _status, whole = self.json_test("test", "--max-steps", "1000000", cwd=directory)
        self.assertEqual(statuses(whole), ["passed", "passed", "passed"])
        _status, alone = self.json_test("test", "--max-steps", "1000000", "--only", "heavy", cwd=directory)
        self.assertEqual([field(item, "code") for item in report_cases(alone)], ["RUNTIME-STEP-LIMIT"])

    def test_max_steps_takes_a_positive_integer_or_unlimited_once(self):
        directory = self.heavy_project()
        for value in ("0", "00", "-1", "+5", "abc", "1e5", ""):
            with self.subTest(value=value):
                status, report = self.json_test("test", "--max-steps", value, cwd=directory)
                self.assertEqual((status, file_codes(report)), (2, [("", "RUNTIME-BDD-USAGE")]))
        status, report = self.json_test("test", "--max-steps", "5", "--max-steps", "6", cwd=directory)
        self.assertEqual((status, file_codes(report)), (2, [("", "RUNTIME-BDD-USAGE")]))
        status, report = self.json_test("test", "--max-steps", cwd=directory)
        self.assertEqual((status, file_codes(report)), (2, [("", "RUNTIME-BDD-USAGE")]))
        # In front of `test` the global option refuses them too.
        for value in ("0", "+5", "abc"):
            with self.subTest(front=value):
                result = self.agentica_test("test", cwd=directory, flags=["--max-steps", value])
                self.assertEqual((result.code, result.stdout, "--max-steps" in result.stderr), (2, "", True))
        # `unlimited` is a value of `test` only: in front of it the global option refuses it.
        result = self.agentica_test("test", cwd=directory, flags=["--max-steps", "unlimited"])
        self.assertEqual((result.code, result.stdout, "--max-steps" in result.stderr), (2, "", True))

    def test_a_max_steps_above_the_most_counts_as_the_most(self):
        directory = self.heavy_project()
        for path in ("test", "specs"):
            for value in ("1000000000001", "99999999999999999999999999"):
                status, report = self.json_test(path, "--max-steps", value, cwd=directory)
                self.assertEqual((status, statuses(report)), (0, ["passed"]), value)
            result = self.agentica_test("--json", path, cwd=directory, flags=["--max-steps", "99999999999999999999"])
            self.assertEqual((result.code, result.json()["passed"]), (0, 1))

    def test_the_std_unit_tests_pass(self):
        # On four schedulers whatever the cores of the runner, so the tasks of std/cache and std/actor race.
        status, report = self.json_test(STD_TESTS, env={"AGENTICA_SCHEDULERS": "4"})
        # A race that fails once in many runs is named by the run that hit it.
        failed = [(file["path"], file["error"]) for file in report["files"] if file["error"]] + [
            (item["name"], item["error"]) for item in report_cases(report) if item["status"] != "passed"]
        self.assertEqual((status, report["passed"], report["failed"]), (0, 171, 0), failed)

    @slow
    def test_a_stderr_flood_a_print_without_end_and_a_flooding_step_listing_hit_the_output_limits(self):
        status, flood = self.json_test(fixture("flood_test.agc"))
        self.assertEqual(status, 1)
        self.assertEqual(flood["failed"], 0)
        self.assertEqual(file_codes(flood), [("tests", "RUNTIME-BDD-OUTPUT-LIMIT")])
        self.assertTrue(flood["files"][0]["output"].startswith("xxx"))
        started = time.monotonic()
        _status, endless = self.json_test(fixture("endless_test.agc"))
        self.assertLess(time.monotonic() - started, min(scaled(15), 25))
        self.assertEqual([(item["status"], field(item, "code")) for item in report_cases(endless)],
                         [("failed", "RUNTIME-BDD-OUTPUT-LIMIT"), ("not_executed", None)])
        started = time.monotonic()
        _status, listing = self.json_test(fixture("listing_flood_test.agc"))
        self.assertLess(time.monotonic() - started, min(scaled(15), 25))
        self.assertEqual(file_codes(listing), [("tests", "RUNTIME-BDD-OUTPUT-LIMIT")])
