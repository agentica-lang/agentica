"""`agentica test` takes the files that did not change from the entries of an earlier compile (compiler/bdd/bdd_group.agc
over compiler/app/kept_build.agc), and reports and keeps the programs that a compile of the whole texts gives.

As in test_kept_on_disk.py, each compile is a process of its own, and the reference is a build folder with no check
cache, which has no entries of modules.
"""
import json
import random
import re

import pytest

from tests.agentica_test import write_files
from tests.package_support import Workspace, dependency
from tests.test_kept_build import Sources
from tests.test_kept_on_disk import Disk, forged, modules
from tests.test_unit_test_groups import STAND_IN, without_times

GREETER = "https://example.com/acme/greeter"

# What the test files of the project of test_kept_build.py use: all of it, the defaults of `deep`, a mark, a template
# with a type of each file, a constant with a regex, a helper that is no test, and a file that does not compile.
SUITES = {
    "test/mid_test.agc": '''import Helper from "helper"
import Mid from "../mid"

def test_mid() -> Result[Void]
  Test.assert(false, "#{Mid.area()} #{Mid.held()} #{Mid.word?("ab")} #{Helper.help()}")
end

def test_text() -> Result[Void] = Test.assert(false, Mid.text(2))
''',
    "test/deep_test.agc": '''import Deep from "../deep"
import Helper from "helper"

def test_deep() -> Result[Void]
  Test.assert(false, "#{Deep.make(1)} #{Deep.Point()} #{Deep.Held()} #{Deep.ENDS} #{Helper.help()}")
end
''',
    "test/kernel_test.agc": '''import Kernel from "../kernel"
import Tools from "../tools"

struct Pen
  size: Int = 1
end

def test_kernel() -> Result[Void]
  Test.assert(false, "#{Kernel.square(3)} #{Tools.count(Pen())} #{Tools.fast(2)}")
end
''',
    "test/pen_test.agc": '''import Regex from "std/regex"
import Tools from "../tools"

struct Pen
  long: Int = 1
  wide: Int = 1
end

def test_pen() -> Result[Void] = Test.assert(Regex.match?("a", /^b/), "#{Tools.count(Pen())}")
''',
    "test/both_test.agc": '''import Main from "mid_test"
import User from "../user"

def test_both() -> Result[Void] = Test.assert(Main.test_mid().ok?, User.use())
''',
    "test/broken_test.agc": '''import Helper from "helper"

def test_broken() -> Result[Void] = Test.assert(Helper.help() == 1, "no")
''',
    "test/helper.agc": '''import Limits from "../limits"

def help() -> String = "#{Limits.BEST} #{Limits.MOST}"
''',
}


class Suite(Disk):
    words = ("--seed", "7", "--json", "test", "test")

    def __init__(self, tmp_path, files, source=None, variables=None):
        ((source or tmp_path / "source") / "test").mkdir(parents=True)
        super().__init__(tmp_path, files, source, variables)

    def report(self, build=None):
        done = self.run(*self.words, build=build)
        assert done.stderr == "", done.stderr
        return done.code, without_times(json.loads(done.stdout)["files"])

    def same(self):
        """The report, which has to be that of the whole compile; so have the programs that it keeps."""
        found = self.report()
        assert found == self.report(self.whole)
        assert self.programs(self.kept) == self.programs(self.whole)
        return found

    def forget_programs(self):
        for build in (self.kept, self.whole):
            for path in (build / "bytecode").glob("*.agcb"):
                path.unlink()


def random_edits(tmp_path, seed, rounds):
    """Tests, compiles and checks after random edits; how many test files ran, how many were compiled together,
    and in how many rounds each file but the broken one ran."""
    chance = random.Random(seed)
    suite = Suite(tmp_path, SUITES)
    sources = Sources(suite.source)
    ran = grouped = complete = 0
    for _ in range(rounds):
        sources.shuffle(chance)
        for name in chance.sample(sorted(SUITES), chance.choice((0, 0, 1, 2))):
            path = suite.source / name
            path.write_text(path.read_text("utf-8") + "\n# One more.\n", encoding="utf-8")
        others = chance.sample(("compile", "check"), chance.choice((0, 0, 1, 2)))
        for word in others:
            assert suite.run(word, "main.agc").code == suite.run(word, "main.agc", build=suite.whole).code, sources.steps
        before = suite.entries()
        _, files = suite.same()
        if all(file["scenarios"] for file in files if not file["path"].endswith("broken_test.agc")):
            # Entries go when a group did not compile with them.
            assert before.keys() <= suite.entries().keys(), sources.steps
            complete += 1
        ran += sum(bool(file["scenarios"]) for file in files)
        grouped += sum(STAND_IN in program for program in suite.programs(suite.kept).values())
    return ran, grouped, complete


def test_edits_report_and_keep_what_a_whole_compile_does(tmp_path):
    ran, grouped, complete = random_edits(tmp_path, 1, 8)
    assert ran > 10 and grouped > 10 and complete > 2


@pytest.mark.slow
@pytest.mark.parametrize("seed", range(2, 6))
def test_many_edits_report_and_keep_what_a_whole_compile_does(tmp_path, seed):
    ran, grouped, complete = random_edits(tmp_path, seed, 60)
    assert ran > 80 and grouped > 40 and complete > 10


USE = 'import M%d from "../m%d"\n\ndef test_go() -> Result[Void] = Test.eq(M%d.go(), 1)\n'


@pytest.fixture
def suite(tmp_path):
    tests = {"test/t%d_test.agc" % at: USE % ((at % 3,) * 3) for at in range(4)}
    return Suite(tmp_path, {**modules(3), **tests, "agentica.toml": 'name = "suite"\n'})


def test_an_edit_compiles_one_file_for_all_the_tests(suite):
    whole = suite.steps("test", "test", build=suite.whole)
    suite.steps("test", "test")
    before = suite.entries()
    assert len(before) == 4
    # A run takes the entries of the tests, and the tests those of the run.
    suite.run("main.agc")
    assert suite.entries() == before
    suite.edit("shared.agc", "m * 2", "m * 3")
    suite.run("main.agc")
    after = suite.entries()
    assert before.keys() == after.keys() and sum(before[name] != after[name] for name in before) == 1
    assert suite.steps("test", "test") < whole * 0.6
    assert suite.entries() == after
    suite.run("main.agc", build=suite.whole)
    suite.run("test", "test", build=suite.whole)
    suite.edit("m1.agc", "m * 2", "m * 4")
    assert suite.same()[0] == 0


def test_a_second_group_takes_what_the_first_one_compiled(suite):
    big = "def one() -> Int = 1\n\n" + "# %s\n" % ("x" * 98) * 1500
    imports = 'import B from "../big"\nimport C from "../m1"\nimport D from "../m2"\n'
    write_files(suite.source, {"big.agc": big, **{
        "test/%s_test.agc" % name: imports + (USE % (0, 0, 0)).replace("1)", "B.one() * C.go() * D.go())")
        for name in ("a1", "a2")}})
    assert suite.steps("test", "test") < suite.steps("test", "test", build=suite.whole) * 0.95
    assert suite.same()[0] == 0
    programs = suite.programs(suite.kept)
    assert [b"big.agc" in programs[name] for name in sorted(programs)] == [True, True, False, False, False, False]


def test_an_entry_that_makes_a_group_fail_goes(suite):
    suite.same()
    good = suite.entries()
    for name, data in good.items():
        (suite.kept / "bytecode" / name).write_bytes(forged(data, b'"files":["', b'"files":["no'))
    for left in ({}, good):
        suite.forget_programs()
        assert suite.same()[0] == 0
        assert suite.entries() == left


def test_an_entry_that_reads_a_constant_of_another_test_makes_the_group_fail(tmp_path):
    source = "%s = [1].map { |x| x }\n\ndef go() -> Int = %s.size\n"
    suite = Suite(tmp_path, {
        "m0.agc": source % ("FIRST", "FIRST"), "m1.agc": source % ("SECOND", "SECOND"),
        "test/a_test.agc": USE % (0, 0, 0), "test/b_test.agc": USE % (1, 1, 1), "agentica.toml": 'name = "suite"\n'})
    suite.same()
    good = suite.entries()
    first, = (name for name, data in good.items() if b"FIRST" in data)
    second, = re.findall(rb'"name":("[^"]*::SECOND"),"reads"', b"".join(good.values()))
    data = forged(good[first], b'"reads":[]', b'"reads":[%s]' % second)
    assert data != good[first]
    (suite.kept / "bytecode" / first).write_bytes(data)
    for entries in ({}, good):
        suite.forget_programs()
        assert suite.same()[0] == 0
        assert suite.entries() == entries


def test_the_steps_of_a_feature_take_the_files_that_did_not_change(tmp_path):
    suite = Suite(tmp_path, {
        **modules(2), "agentica.toml": 'name = "suite"\n',
        "go.feature": "Feature: Go\n\n  Scenario: go\n    Then it is 1 and 1\n",
        "steps.agc": '''import BDD from "std/bdd"
import M0 from "m0"
import M1 from "m1"

def main() -> Void
  BDD.run([
    BDD.step("it is {int} and {int}") do |ctx, args|
      BDD.assert(ctx, "#{args[0]} #{args[1]}" == "#{M0.go()} #{M1.go()}", "no")
    end,
  ])
end
'''})
    suite.words = ("--json", "test", "go.feature", "--steps", "steps.agc")
    assert suite.same()[0] == 0
    before = suite.entries()
    suite.edit("m1.agc", "m * 2", "m * 4")
    assert suite.same()[0] == 0
    after = suite.entries()
    assert before.keys() == after.keys() and sum(before[name] != after[name] for name in before) == 1
    assert len(suite.programs(suite.kept)) == 1


def test_a_run_refuses_the_test_group_that_an_entry_of_the_tests_imports(tmp_path):
    ws = Workspace(tmp_path / "ws")
    suite = Suite(tmp_path, {
        "gen.agc": 'import Greet from "pkg/greeter/greet"\n\ndef hello() -> String = Greet.hello()\n',
        "main.agc": 'import Gen from "gen"\n\ndef main() -> Void\n  puts(Gen.hello())\nend\n',
        **{"test/%s_test.agc" % name: 'import Gen from "../gen"\n\n'
           'def test_hello() -> Result[Void] = Test.eq(Gen.hello(), "hi")\n' for name in "ab"},
    }, source=ws.project, variables=ws.cache_variables)
    ws.add_package("greeter", GREETER, {"greet.agc": 'def hello() -> String = "hi"\n'}, tag="v1.0.0")
    ws.write_manifest({"greeter": {**dependency(GREETER, tag="v1.0.0"), "group": "test"}})
    ws.write_lock()
    assert suite.same()[0] == 0
    assert len(suite.entries()) == 2
    refused = suite.run("main.agc")
    assert refused.code == 1 and "CHECK-IMPORT-PACKAGE" in refused.stderr
    assert refused == suite.run("main.agc", build=suite.whole)
