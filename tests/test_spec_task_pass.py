"""`Task.pass()` (site/content/library/concurrency/task.md): the checker's rules and the step limit, through the CLI.
What it does at run time is the VM golden tests/fixtures/vm/task-pass.agc."""

import pytest

from tests.agentica_test import cli, run
from tests.spec_support import assert_rule, check_diagnostic, main_of


@pytest.mark.parametrize("program, code, text", [
    (main_of("Task.pass()", "Task.pass"), None, None),
    (main_of("Task.pass(1)"), "CHECK-ARITY", "Task.pass(1)"),
    ("WAIT = Task.pass()\n\n" + main_of("puts(1)"), "CHECK-VOID-VALUE", "Task.pass()"),
])
def test_rules(tmp_path, program, code, text):
    assert_rule(check_diagnostic(program, tmp_path), program, code, text)


@pytest.mark.parametrize("call", ["Thread.pass", "Thread.pass()", "Fiber.yield", "Fiber.yield()"])
def test_the_name_of_another_language_gets_the_name_here(tmp_path, call):
    found = check_diagnostic(main_of(call), tmp_path)
    assert found["code"].startswith("CHECK-") and "Task.pass()" in found["help"], found


def test_a_pass_counts_steps_as_any_call(tmp_path):
    path = tmp_path / "program.agc"
    path.write_text("def main() -> Void\n  while true\n    Task.pass()\n  end\nend\n", encoding="utf-8")
    result = run(cli() + ["--json", "--max-steps", "5000", str(path)])
    assert result.code == 1 and "RUNTIME-STEP-LIMIT" in result.stderr, result.stderr


def test_a_timer_fires_while_another_task_passes(tmp_path):
    """How many turns the loop takes depends on the clock, so this is no golden."""
    path = tmp_path / "program.agc"
    path.write_text("def main() -> Void\n  sleeper = Task.spawn do\n    Task.sleep(5)\n    7\n  end\n\n"
                    "  while Task.alive?(sleeper)\n    Task.pass()\n  end\n\n  puts(Task.await(sleeper))\nend\n",
                    encoding="utf-8")
    result = run(cli() + ["--schedulers", "1", str(path)])
    assert (result.code, result.stdout) == (0, "7\n"), result.stderr
