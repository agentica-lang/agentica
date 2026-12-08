"""Task.monitor's Ref, Task.demonitor and Task.alive? through the product CLI: the rules and their diagnostic codes and
spans.

A rule case is `(program, code, covered text)`: the code of the diagnostic and the source text its range covers.
A program that must check clean has no code.
"""

import pytest

from tests.spec_support import assert_rule, check_many, main_of

WORK = "def work() -> Int = 1\n\n"
SETUP = ["task = Task.spawn(&work)", "downs: Channel[TaskDown] = Channel.new(1)"]
MONITOR = "Task.monitor(task, downs) do |down| down end"

RULES = {
    "Task.monitor gives the Ref that Task.demonitor takes, which gives a Bool": (
        WORK + main_of(*SETUP, "ref: Ref = " + MONITOR, "removed: Bool = Task.demonitor(ref)", "puts(removed)"),
        None, None),
    "the Ref of a monitor may be dropped": (WORK + main_of(*SETUP, MONITOR, "puts(task.id)"), None, None),
    "a monitor through a TaskRef gives a Ref too": (
        main_of("downs: Channel[TaskDown] = Channel.new(1)",
                "ref = Task.monitor(Task.current, downs) do |down| down end", "puts(Task.demonitor(ref))"), None, None),
    "Task.demonitor takes a Ref, not the task": (
        WORK + main_of(SETUP[0], "puts(Task.demonitor(task))"), "CHECK-TYPE-MISMATCH", "task"),
    "Task.demonitor gives a Bool": (
        WORK + main_of(*SETUP, "ref = " + MONITOR, "n: Int = Task.demonitor(ref)"), "CHECK-TYPE-MISMATCH",
        "Task.demonitor(ref)"),
    "Task.demonitor takes one argument": (main_of("puts(Task.demonitor())"), "CHECK-ARITY", "Task.demonitor()"),
    "alive? takes a Task or a TaskRef, as a call or a method": (
        WORK + main_of(SETUP[0], "a: Bool = Task.alive?(task)", "puts(a and task.alive? and Task.current.alive?)"),
        None, None),
    "Task.alive? takes no other value": (main_of("puts(Task.alive?(1))"), "CHECK-TYPE-MISMATCH", "1"),
    "done? is not a method of a task": (WORK + main_of(SETUP[0], "puts(task.done?)"), "CHECK-UNKNOWN-METHOD", None),
}


@pytest.fixture(scope="module")
def batch(tmp_path_factory):
    """The programs of the table, checked by one `check` call."""
    return check_many([rule[0] for rule in RULES.values()], tmp_path_factory.mktemp("task_monitor"))


@pytest.mark.parametrize("name", list(RULES))
def test_task_monitor_rules(batch, name):
    program, code, text = RULES[name]
    assert_rule(batch(program), program, code, text)
