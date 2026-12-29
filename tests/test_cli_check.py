"""`agentica check [PATH...]` through the product CLI (issue #813): one file answers as it always did, and several
files, a folder or no path check every `.agc` file and end with a count. The cases read the JSON form and assert codes,
file names, counts and exit statuses, never message text; the text form is checked by its exit status and streams."""
import json
import os
import re

import pytest

from tests.agentica_test import cli, run, skip, skip_if, unreadable, vm_environment, SKIP_BUILD, SKIP_HARNESS
from tests.span_support import problem

LIBRARY = "def one() -> Int\n  return 1\nend\n"
ROOT_USER = hasattr(os, "geteuid") and os.geteuid() == 0
PROGRAM = 'def main() -> Void\n  puts("ok")\nend\n'
BROKEN_TYPE = 'def main() -> Void\n  x: Int = "a"\n  puts(x)\nend\n'
BROKEN_SYNTAX = "x = 1\n"


def check(*words, cwd):
    return run(cli() + ["check", *words], env=vm_environment(), cwd=cwd)


def check_json(*words, cwd):
    return run(cli() + ["--json", "check", *words], env=vm_environment(), cwd=cwd)


def lay_out(root, files):
    for name, text in files.items():
        path = root / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text, encoding="utf-8")


def document(result, status):
    """The JSON document of a run over several files, after its exit status and empty stderr."""
    assert (result.code, result.stderr) == (status, "")
    return json.loads(result.stdout)


def verdicts(report):
    """file -> the code of its diagnostic, "" for a file that passed."""
    return {entry["file"]: entry.get("diagnostic", {}).get("code", "") for entry in report["files"]}


def test_one_file_keeps_its_output(tmp_path):
    lay_out(tmp_path, {"lib.agc": LIBRARY, "bad.agc": BROKEN_TYPE})
    passed = check("lib.agc", cwd=tmp_path)
    assert (passed.code, passed.stdout, passed.stderr) == (0, "check ok\n", "")
    assert check_json("lib.agc", cwd=tmp_path).stdout == '{"ok":true}\n'
    failed = check_json("bad.agc", cwd=tmp_path)
    assert problem(failed, "CHECK-TYPE-MISMATCH", 1)["file"] == "bad.agc"


def test_several_files_check_all_and_count(tmp_path):
    lay_out(tmp_path, {"a.agc": PROGRAM, "b.agc": LIBRARY})
    result = check("a.agc", "b.agc", cwd=tmp_path)
    assert (result.code, result.stderr) == (0, "")
    assert result.stdout.endswith("2 files\n")
    report = document(check_json("a.agc", "b.agc", cwd=tmp_path), 0)
    assert (report["ok"], report["checked"], report["failed"]) == (True, 2, 0)
    assert verdicts(report) == {"a.agc": "", "b.agc": ""}


def test_one_failure_among_many_does_not_stop_the_others(tmp_path):
    lay_out(tmp_path, {"a.agc": PROGRAM, "bad.agc": BROKEN_TYPE, "syntax.agc": BROKEN_SYNTAX, "z.agc": LIBRARY})
    report = document(check_json(".", cwd=tmp_path), 1)
    assert (report["ok"], report["checked"], report["failed"]) == (False, 4, 2)
    assert verdicts(report) == {
        "a.agc": "", "bad.agc": "CHECK-TYPE-MISMATCH", "syntax.agc": "PARSE-TOP-LEVEL-STATEMENT", "z.agc": ""}
    assert [entry["ok"] for entry in report["files"]] == [True, False, False, True]
    text = check(".", cwd=tmp_path)
    assert (text.code, text.stdout) == (1, "")
    assert "bad.agc" in text.stderr and "syntax.agc" in text.stderr and text.stderr.rstrip().endswith("2 of 4 files")


def test_a_folder_skips_hidden_folders_build_and_the_deps_of_a_project(tmp_path):
    lay_out(tmp_path, {
        "agentica.toml": 'name = "demo"\n',
        "main.agc": PROGRAM,
        "src/lib.agc": LIBRARY,
        "src/deep/more.agc": LIBRARY,
        "notes.txt": "not a source",
        "deps/pkg/broken.agc": BROKEN_SYNTAX,
        ".hidden/broken.agc": BROKEN_SYNTAX,
        "src/.cache/broken.agc": BROKEN_SYNTAX,
        "_build/bench/broken.agc": BROKEN_SYNTAX,
        "src/_build/broken.agc": BROKEN_SYNTAX,
    })
    report = document(check_json(cwd=tmp_path), 0)
    assert sorted(verdicts(report)) == ["main.agc", "src/deep/more.agc", "src/lib.agc"]
    inside = document(check_json("src", cwd=tmp_path), 0)
    assert sorted(verdicts(inside)) == ["src/deep/more.agc", "src/lib.agc"]


def test_a_path_that_names_nothing_is_a_usage_error_and_checks_no_file(tmp_path):
    lay_out(tmp_path, {"bad.agc": BROKEN_TYPE, "empty/readme.txt": "x"})
    for words in (["bad.agc", "absent.agc"], ["empty"], ["--bogus"]):
        failed = check_json(*words, cwd=tmp_path)
        assert problem(failed, "QUERY-USAGE", 2)["file"] == "<arguments>"
    nothing = check_json(cwd=tmp_path / "empty")
    assert problem(nothing, "QUERY-USAGE", 2)["file"] == "<arguments>"


def test_one_absent_file_is_a_json_diagnostic_under_json(tmp_path):
    missing = check_json("absent.agc", cwd=tmp_path)
    assert problem(missing, "QUERY-USAGE", 2)["file"] == "absent.agc"
    assert check("absent.agc", cwd=tmp_path).code == 2


def test_stdin_stays_a_one_file_form(tmp_path):
    lay_out(tmp_path, {"lib.agc": LIBRARY})
    buffer = run(cli() + ["--json", "check", "--stdin", "lib.agc"], env=vm_environment(), cwd=tmp_path,
                 stdin=BROKEN_TYPE.encode())
    assert problem(buffer, "CHECK-TYPE-MISMATCH", 1)["file"] == "lib.agc"
    for words in (["--stdin", "a.agc", "b.agc"], ["lib.agc", "--stdin", "lib.agc"]):
        refused = check(*words, cwd=tmp_path)
        assert (refused.code, refused.stdout) == (2, "")


def test_json_may_follow_the_path(tmp_path):
    lay_out(tmp_path, {"lib.agc": LIBRARY})
    result = check("lib.agc", "--json", cwd=tmp_path)
    assert (result.code, result.stdout, result.stderr) == (0, '{"ok":true}\n', "")


@skip_if(ROOT_USER, SKIP_HARNESS, "root can read any file")
def test_an_unreadable_file_is_status_2_and_the_others_are_still_reported(tmp_path):
    lay_out(tmp_path, {"a.agc": PROGRAM, "bad.agc": BROKEN_TYPE, "locked.agc": LIBRARY})
    with unreadable(tmp_path / "locked.agc"):
        report = document(check_json(".", cwd=tmp_path), 2)
        assert verdicts(report) == {"a.agc": "", "bad.agc": "CHECK-TYPE-MISMATCH", "locked.agc": "QUERY-USAGE"}
        assert (report["checked"], report["failed"]) == (3, 2)
        text = check(".", cwd=tmp_path)
        assert (text.code, text.stdout) == (2, "")
        assert text.stderr.rstrip().endswith("2 of 3 files")


def test_ai_names_each_failing_file_apart_from_the_last_line(tmp_path):
    lay_out(tmp_path, {"a.agc": BROKEN_TYPE, "b.agc": BROKEN_SYNTAX})
    result = run(cli() + ["--ai", "check", "."], env=vm_environment(), cwd=tmp_path)
    assert (result.code, result.stdout) == (1, "")
    lines = result.stderr.splitlines()
    assert lines.count("a.agc:") == 1 and lines.count("b.agc:") == 1
    assert [line for line in lines if line.startswith("check failed")] == ["check failed: 2 of 2 files"]


def test_a_problem_of_an_imported_file_is_shown_once(tmp_path):
    importer = 'import {bad} from "lib"\n\ndef %s() -> Int = bad()\n'
    lay_out(tmp_path, {"lib.agc": 'def bad() -> Int = "x"\n', "a.agc": importer % "a", "b.agc": importer % "b"})
    report = document(check_json(".", cwd=tmp_path), 1)
    assert (report["checked"], report["failed"]) == (3, 1)
    assert verdicts(report) == {"a.agc": "", "b.agc": "", "lib.agc": "CHECK-TYPE-MISMATCH"}
    text = check(".", cwd=tmp_path)
    assert text.stderr.count("CHECK-TYPE-MISMATCH") == 1 and text.stderr.rstrip().endswith("1 of 3 files")
    apart = document(check_json("a.agc", "b.agc", cwd=tmp_path), 1)
    assert (apart["checked"], apart["failed"]) == (2, 1)
    assert verdicts(apart)["a.agc"] == "CHECK-TYPE-MISMATCH"


def test_an_import_cycle_still_fails(tmp_path):
    lay_out(tmp_path, {"a.agc": 'import {b} from "b"\n\ndef a() -> Int = b()\n',
                       "b.agc": 'import {a} from "a"\n\ndef b() -> Int = a()\n'})
    report = document(check_json(".", cwd=tmp_path), 1)
    assert report["failed"] >= 1
    assert "CHECK-IMPORT-CYCLE" in verdicts(report).values()


# Two projects whose files import the same names, for a run that shares what it parsed between them: modules that many
# files import (with constants, a generic function that needs JSON and a private one), a module block, std/, a test file,
# and a type error, a syntax error and an import cycle in files that others import.
SHAPES = """LIMITS = [%s, 200, 300, 400, 500, 600, 700, 800]

struct Shape
  name: String
  size: Int
end

def make(name: String) -> Shape
  size = LIMITS[0] + extra(name)
  Shape(name: name, size: size)
end

def text[T](value: T) -> String
  out = JSON.encode(value)
  out
end

private

def extra(name: String) -> Int
  count = name.length
  count + 1
end
"""
BASE = """import Shapes from "shapes"
import Queue from "std/queue"

module Tools
  def twice(n: Int) -> Int = n * 2
end

def build(name: String) -> Shapes.Shape
  names = Queue.from([name])
  Shapes.make(name + Queue.size(names).to_s)
end
"""
USER = """import Base from "base"
import Shapes from "shapes"

def %s() -> String
  shape = Base.build("x")
  Shapes.text(shape) + shape.%s.to_s
end
"""
USES_BAD = 'import B from "%s"\n\ndef used() -> Int = B.one()\n'


def project(name, limit):
    files = {
        "agentica.toml": 'name = "%s"\n' % name,
        "shapes.agc": SHAPES % limit,
        "base.agc": BASE,
        "a.agc": USER % ("a", "size"),
        "b.agc": USER % ("b", "name"),
        "c.agc": USER % ("c", "missing"),
        "type.agc": 'import S from "shapes"\n\ndef one() -> Int = S.make("x")\n',
        "syntax.agc": "def one() -> Int = = 1\n",
        "uses_type.agc": USES_BAD % "type",
        "uses_type_too.agc": USES_BAD % "type",
        "uses_syntax.agc": USES_BAD % "syntax",
        "cycle_a.agc": 'import {b} from "cycle_b"\n\ndef a() -> Int = b()\n',
        "cycle_b.agc": 'import {a} from "cycle_a"\n\ndef b() -> Int = a()\n',
        "z_test.agc": 'import Base from "base"\n\n'
                      'def test_builds() -> Result[Void] = Test.assert(Base.build("x").size > 0, "a size")\n',
    }
    return {"%s/%s" % (name, path): text for path, text in files.items()}


STYLES = {"json": ["--json"], "plain": [], "ai": ["--ai"]}


def told_apart(root, problem):
    """What tells two problems of a run in `root` apart. A file has the name it was given, or its whole path in an
    importer."""
    return ((root / problem["file"]).resolve(), problem["code"], problem.get("key_path"), str(problem.get("range")))


def compare_with_single_runs(root, names, together, alone):
    """Asserts that `together`, the answers of a run in `root` over `names` by form, are those of `alone`, one run for
    each file by form and name; the JSON report. A file that only `imports` a problem met alone one that the run shows,
    in the file that the entry names."""
    report = document(together["json"], int(any(alone["json", name].code for name in names)))
    assert [entry["file"] for entry in report["files"]] == names
    texts = {key: "" for key in together if key != "json"}
    shown = [told_apart(root, entry["diagnostic"]) for entry in report["files"] if "diagnostic" in entry]
    for name, entry in zip(names, report["files"]):
        answer = alone["json", name]
        if entry["ok"]:
            assert answer.code == 0, name
            continue
        found = json.loads(answer.stderr)
        if "imports" in entry:
            assert found["file"] != name and told_apart(root, found) in shown, name
            assert (root / entry["imports"]).resolve() == (root / found["file"]).resolve(), name
            continue
        assert entry["diagnostic"] == found, name
        for key in texts:
            text = alone[key, name].stderr
            texts[key] += text.replace("check failed: 1 error", name + ":", 1) if key == "ai" else text
    total = "check failed: %d of %d files\n" % (report["failed"], len(names))
    for key, text in texts.items():
        assert (together[key].code, together[key].stdout, together[key].stderr) == (1, "", text + total)
    return report


def test_a_run_over_many_files_answers_as_one_run_for_each(tmp_path):
    lay_out(tmp_path, {**project("one", "100"), **project("two", "7")})
    names = [path.relative_to(tmp_path).as_posix() for path in sorted(tmp_path.glob("*/*.agc"))]
    given = ["two/a.agc", *names, "one/a.agc", "one/type.agc"]
    # A file given twice is checked once, at its first place.
    names = list(dict.fromkeys(given))

    def ask(key, *words, build):
        environment = vm_environment({"AGENTICA_BUILD_DIR": str(tmp_path / build)})
        return run(cli() + [*STYLES[key], "check", *words], env=environment, cwd=tmp_path)

    alone = {(key, name): ask(key, name, build="alone") for key in STYLES for name in names}
    for _ in ("cold", "warm"):
        # Each form has its own cold run.
        together = {key: ask(key, *given, build="b-" + key) for key in STYLES}
        report = compare_with_single_runs(tmp_path, names, together, alone)
    codes = {entry["diagnostic"]["code"] for entry in report["files"] if "diagnostic" in entry}
    assert {"CHECK-TYPE-MISMATCH", "CHECK-IMPORT-CYCLE"} < codes and len(codes) >= 4
    assert sum(entry["ok"] for entry in report["files"]) == 10

    # An edit of a module leaves the entries of its importers stale: their stubs are read, not vouched for, and read
    # again in full. The first edit changes nothing for them; the second breaks a file that did not change.
    shapes = tmp_path / "one" / "shapes.agc"
    body = shapes.read_text(encoding="utf-8").replace("count + 1", "count + 2")
    field = body.replace("size: Int", "total: Int").replace("size: size", "total: size")
    for label, text, passed in (("body", body, 10), ("field", field, 8)):
        shapes.write_text(text, encoding="utf-8")
        alone = {("json", name): ask("json", name, build="fresh-" + label) for name in names}
        together = {"json": ask("json", *given, build="b-json")}
        report = compare_with_single_runs(tmp_path, names, together, alone)
        assert sum(entry["ok"] for entry in report["files"]) == passed, label


def test_a_module_that_many_files_import_is_parsed_once_in_a_run(tmp_path):
    """Counted in VM steps, which are the same on every run: a second importer costs little beside a big module."""
    if "trace off" in run(cli() + ["--version"], env=vm_environment(), cwd=tmp_path).stdout:
        skip(SKIP_BUILD, "the CLI was built with TRACE=0")
    body = "\n".join("def f%d(n: Int, text: String) -> String\n  m = n + %d\n  text + m.to_s\nend\n" % (i, i)
                     for i in range(300))
    files = {"big.agc": body}
    files.update({"u%d.agc" % i: 'import B from "big"\n\ndef u() -> String = B.f%d(1, "a")\n' % i for i in range(8)})
    lay_out(tmp_path, files)

    def steps(*names):
        trace = tmp_path / "trace"
        environment = vm_environment({"AGENTICA_VM_TRACE": "profile", "AGENTICA_VM_TRACE_FILE": str(trace)})
        assert run(cli() + ["check", *names], env=environment, cwd=tmp_path).code == 0
        found = re.search(r"profile total .*?steps=(\d+)", trace.read_text(encoding="utf-8"))
        trace.unlink()
        return int(found.group(1))

    steps("u0.agc")
    # The others were not checked before: a file that passed is not checked again.
    one, many = steps("u1.agc"), steps(*("u%d.agc" % i for i in range(2, 8)))
    assert many < 3 * one, (one, many)
