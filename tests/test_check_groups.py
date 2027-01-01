"""`agentica check` over several files checks them together (issue #2348, compiler/analysis/check_group.agc).

A run must answer, byte for byte, what one run for each file answers, which checks the file alone. The driver in
tests/fixtures/check-groups/ says which files passed as a group, so a group that holds nothing fails here.
"""
import json
import random
import re

import pytest

from tests.agentica_test import (
    POSIX_PYTHON, ROOT, SKIP_BUILD, cli, host_only, run, skip, vm_environment,
)
from tests.package_support import Workspace, dependency
from tests.test_check_cache import sealed, wide_template
from tests.test_cli_check import STYLES, compare_with_single_runs, lay_out, project
from tests.test_spec_package_native_build import module_folder, path_dependency

DRIVER = ROOT / "tests" / "fixtures" / "check-groups" / "driver.agc"

TEMPLATES = '''def fields[T](value: T) -> String
  out: List[String] = []
  comptime for field in T.members
    out = out.push("#{value[field] + 1}")
  end

  out.join(",")
end

def names[T](value: T) -> String
  out: List[String] = []
  comptime for field in T.members
    out = out.push(field.name)
  end

  out.join(",")
end
'''
ROW = '''import Templates from "templates"

struct Row
  %s
end

def shown() -> String = Templates.%s(Row(%s))
'''
HOST = '''host module Panel
  def show(text: String) -> Void
end

def shown() -> Void
  Panel.show("%s")
end
'''
NATIVE = '''extern module "demo"
  def add(a: Int, b: Int) -> Int
end

def sum() -> Int = add(1, %s)
'''

# The files of a project beside those of tests.test_cli_check.project, and whether each passes in the group. A file that
# passes alone and not in the group is one that the group leaves out for a reason of its own.
FILES = {
    "nested/a.agc": (True, 'import A from "../a"\n\ndef a() -> String = A.a()\n'),
    "other/a.agc": (True, "struct Shape\n  a: Int\nend\n\ndef a() -> Shape = Shape(a: 1)\n"),
    "main_ok.agc": (True, 'import A from "a"\n\ndef main() -> Void\n  puts(A.a())\nend\n'),
    "main_too.agc": (True, 'def main() -> Void\n  puts("x")\nend\n'),
    "main_bad.agc": (False, "def main() -> Int = 1\n"),
    "missing.agc": (False, 'import N from "nowhere"\n\ndef a() -> Int = N.a()\n'),
    "missing_name.agc": (False, 'import {nope} from "shapes"\n\ndef a() -> Int = nope()\n'),
    "utf8.agc": (False, b"# \xff\n"),
    "empty.agc": (True, ""),
    "constant.agc": (False, 'LIMIT = 1 + "a"\n\ndef limit() -> Int = LIMIT\n'),
    "uses_constant.agc": (False, 'import C from "constant"\n\ndef a() -> Int = C.limit()\n'),
    "signature.agc": (False, "def one(a: Nope) -> Int = 1\n"),
    "uses_signature.agc": (False, 'import S from "signature"\n\ndef a() -> Int = S.one(1)\n'),
    "unused.agc": (False, 'import Shapes from "shapes"\n\ndef one() -> Int = 1\n'),
    "uses_unused.agc": (False, 'import U from "unused"\n\ndef a() -> Int = U.one()\n'),
    "own_and_imported.agc": (False, 'import T from "type"\n\ndef a() -> String = T.one()\n\ndef b() -> Int = "x"\n'),
    "templates.agc": (False, TEMPLATES),
    "row_ok.agc": (False, ROW % ("a: Int", "fields", "a: 1")),
    "row_bad.agc": (False, ROW % ("a: String", "fields", 'a: "x"')),
    "uses_row_bad.agc": (False, 'import R from "row_bad"\n\ndef a() -> String = R.shown()\n'),
    "host_a.agc": (True, HOST % "a"),
    "host_b.agc": (False, HOST % "b"),
    "native_a.agc": (True, NATIVE % "1"),
    "native_b.agc": (True, NATIVE % "2"),
    "native_bad.agc": (False, NATIVE % '"a"'),
    "steps.agc": (False, "def helper() -> Int = 1\n"),
    "helped_test.agc": (False, "def test_a() -> Result[Void] = ok()\n\ndef helped() -> Int = 1\n"),
    "helps_test.agc": (False, 'import {helped} from "helped_test"\n\n'
                              'def test_a() -> Result[Void] = Test.assert(helped() == 1, "no")\n'),
    "bad_test.agc": (False, "def test_a() -> Int = 1\n"),
}
# Of the files of tests.test_cli_check.project.
PASS = {"shapes.agc", "base.agc", "a.agc", "b.agc", "z_test.agc"}


def ask(root, build, *words, **variables):
    return run(cli() + [*words], cwd=root,
               env=vm_environment({"AGENTICA_BUILD_DIR": str(root / build), **variables}))


def together_as_alone(root, given, **variables):
    """Runs `check` over `given` cold, warm and with no cache in each form, against one run for each file; the report."""
    names = list(dict.fromkeys(given))
    alone = {(key, name): ask(root, "alone", *STYLES[key], "check", name, **variables)
             for key in STYLES for name in names}
    for flags in ((), (), ("--no-cache",)):
        together = {key: ask(root, "b-" + key, *flags, *STYLES[key], "check", *given, **variables) for key in STYLES}
        report = compare_with_single_runs(root, names, together, alone)
    return report


def batches(root, names, cache="", **variables):
    """[files that passed as a group, files left] for each batch of `names`, with the check cache in the folder
    `cache` if there is one."""
    done = run(cli() + [str(DRIVER), str(ROOT / "stdlib"), str(cache), *names], cwd=root, env=vm_environment(variables))
    assert done.code == 0, done.stderr
    return [json.loads(line) for line in done.stdout.splitlines()]


def test_awkward_files_answer_together_as_they_do_alone(tmp_path):
    lay_out(tmp_path, project("one", "100"))
    for name, (_, text) in FILES.items():
        path = tmp_path / "one" / name
        path.parent.mkdir(exist_ok=True)
        path.write_bytes(text if isinstance(text, bytes) else text.encode())
    names = [path.relative_to(tmp_path).as_posix() for path in sorted(tmp_path.glob("one/**/*.agc"))]
    report = together_as_alone(tmp_path, ["one/uses_type.agc", *names, "one/a.agc"])
    # Alone, a file passes that a group leaves out: the second `host module Panel`, a template of which another file
    # asks a bad instance, and a test file that another one imports and the file that imports it.
    codes = {entry["file"]: entry["ok"] for entry in report["files"]}
    assert all(codes["one/" + name] for name in ("host_b.agc", "templates.agc", "row_ok.agc", "steps.agc", "helped_test.agc", "helps_test.agc"))

    expected = {"one/" + name for name in PASS | {name for name, (passes, _) in FILES.items() if passes}}
    assert all(codes[name] for name in expected)
    (tmp_path / "entries").mkdir()
    for cache in ("", tmp_path / "entries", tmp_path / "entries"):
        assert {name for passed, _ in batches(tmp_path, names, cache) for name in passed} == expected
    assert any((tmp_path / "entries").iterdir())


def answer_as_alone(root, names, passing, **variables):
    """Checks that a run over `names` answers as one run for each file, and which pass as a group."""
    alone = {("json", name): ask(root, "alone", "--json", "check", name, **variables) for name in names}
    together = {"json": ask(root, "b-%d" % len(names), "--no-cache", "--json", "check", *names, **variables)}
    compare_with_single_runs(root, names, together, alone)
    assert sorted(name for passed, _ in batches(root, names, **variables) for name in passed) == passing, names


def test_test_files_read_as_modules_first_are_checked_alone(tmp_path):
    """No root of the group is left that was read as a test file: the only one does not link."""
    lay_out(tmp_path, {
        "a_test.agc": 'import T from "t_test"\nimport U from "u_test"\n\ndef helper() -> Int = 1\n',
        "t_test.agc": "def test_a() -> Int = 1\n", "u_test.agc": "def test_b() -> Int = 1\n"})
    names = ["a_test.agc", "t_test.agc", "u_test.agc"]
    answer_as_alone(tmp_path, names, [])
    answer_as_alone(tmp_path, names[::-1], [])


def test_a_file_of_the_project_and_of_a_library_is_checked_alone(tmp_path):
    lay_out(tmp_path, {
        "agentica.toml": 'name = "demo"\n\n[style]\nmax_line_width = 60\n',
        "main.agc": 'import W from "pkg/foo/wide"\n\ndef a() -> Int = W.one()\n',
        "agc_libs/foo/wide.agc": "# %s\ndef one() -> Int = 1\n" % ("x" * 80),
        "b.agc": "def b() -> Int = 1\n", "c.agc": 'import B from "b"\n\ndef c() -> Int = B.b()\n'})
    names = ["main.agc", "agc_libs/foo/wide.agc", "b.agc", "c.agc"]
    answer_as_alone(tmp_path, names, ["b.agc", "c.agc"])
    answer_as_alone(tmp_path, names[::-1], ["b.agc", "c.agc"])


def test_a_file_of_the_project_and_of_a_package_is_checked_alone(tmp_path):
    ws = Workspace(tmp_path)
    git = "https://example.test/owner/greeter"
    ws.add_package("greeter", git, {"greet.agc": 'import X from "pkg/other/x"\n\ndef hello() -> Int = X.one()\n'},
                   tag="v1.0.0")
    ws.write_manifest({"greeter": dependency(git, tag="v1.0.0")})
    ws.write_lock()
    lay_out(ws.project, {"agc_libs/other/x.agc": "def one() -> Int = 1\n",
                         "main.agc": 'import G from "pkg/greeter/greet"\n\ndef a() -> Int = G.hello()\n',
                         "b.agc": "def b() -> Int = 1\n", "c.agc": 'import B from "b"\n\ndef c() -> Int = B.b()\n'})
    names = ["deps/greeter/greet.agc", "main.agc", "b.agc", "c.agc"]
    variables = {"AGENTICA_PATH": "", **ws.cache_variables}
    answer_as_alone(ws.project, names, ["b.agc", "c.agc"], **variables)
    # Here main.agc fails to load, and nothing else met greet.agc as a file of a package.
    answer_as_alone(ws.project, names[::-1], ["b.agc", "c.agc", "deps/greeter/greet.agc"], **variables)


def test_step_programs_are_a_group_of_their_own(tmp_path):
    lay_out(tmp_path, {**{"%s/steps.agc" % name: 'import B from "../base"\n\ndef %s() -> Int = B.b()\n' % name
                          for name in ("one", "two")},
                       "agentica.toml": 'name = "steps"\n', "base.agc": "def b() -> Int = 1\n",
                       "bad.agc": 'import B from "base"\n\ndef c() -> String = B.b()\n'})
    names = ["base.agc", "one/steps.agc", "bad.agc", "two/steps.agc"]
    together_as_alone(tmp_path, names)
    assert batches(tmp_path, names) == [[["base.agc"], ["bad.agc"]], [["one/steps.agc", "two/steps.agc"], []]]


def test_an_edit_leaves_no_entry_that_hides_a_problem(tmp_path):
    """The modules that pass beside a broken one get their entries; each step breaks or mends one of them."""
    lay_out(tmp_path, {**project("one", "100"), "one/templates.agc": TEMPLATES,
                       "one/row.agc": ROW % ("a: Int", "fields", "a: 1"),
                       "one/uses_row.agc": 'import R from "row"\n\ndef a() -> String = R.shown()\n'})
    names = sorted(path.relative_to(tmp_path).as_posix() for path in tmp_path.glob("one/*.agc"))
    steps = [
        ("shapes.agc", "count + 1", 'count + "a"'), ("base.agc", "n * 2", "n * true"),
        ("shapes.agc", 'count + "a"', "count + 1"), ("row.agc", "a: Int", "a: String"), ("row.agc", "a: 1", 'a: "x"'),
        ("base.agc", "n * true", "n * 2"), ("templates.agc", "value[field] + 1", "value[field]"),
        ("templates.agc", "value[field]}", "value[field] * 2}"), ("row.agc", '"x"', "1"),
        ("row.agc", "a: String", "a: Int"),
    ]
    passed = []
    for at, (name, old, new) in enumerate(steps):
        edit(tmp_path / "one" / name, old, new)
        alone = {("json", each): ask(tmp_path, "fresh-%d" % at, "--json", "check", each) for each in names}
        report = compare_with_single_runs(tmp_path, names, {"json": ask(tmp_path, "kept", "--json", "check", *names)}, alone)
        passed.append(sum(entry["ok"] for entry in report["files"]))
    assert min(passed) < max(passed) and passed[-1] == max(passed), passed


def edit(path, old, new):
    text = path.read_text(encoding="utf-8")
    assert old in text, (path, old)
    path.write_text(text.replace(old, new), encoding="utf-8")


def kept_as_alone(root, names, **variables):
    """The JSON report of a run over `names` that keeps its check cache, compared with one run without it for each."""
    alone = {("json", name): ask(root, "none", "--no-cache", "--json", "check", name, **variables) for name in names}
    kept = ask(root, "kept", "--json", "check", *names, **variables)
    if len(names) == 1:
        one = alone["json", names[0]]
        assert (kept.code, kept.stdout, kept.stderr) == (one.code, one.stdout, one.stderr), names
        return {"files": [{"file": names[0], "ok": kept.code == 0}], "failed": int(kept.code != 0)}
    return compare_with_single_runs(root, names, {"json": kept}, alone)


def test_edits_of_modules_that_only_importers_read_leave_no_entry_that_hides_a_problem(tmp_path):
    """The edited modules are not among the files given, so the group takes them from the cache when it can."""
    test = 'import %s\n\ndef test_%s() -> Result[Void] = Test.assert(%s, "no")\n'
    lay_out(tmp_path, {
        "low.agc": "PAUSE = 1000 * 60 * 60 * 24 + 1000\n\ndef low() -> Int\n  1\nend\n",
        "mid.agc": 'import Low from "low"\n\ndef mid() -> Int\n  Task.sleep(Low.PAUSE)\n  Low.low()\nend\n',
        **{"%s.agc" % name: 'import Mid from "mid"\n\ndef %s() -> Int = Mid.mid()\n' % name for name in "ab"},
        "a_test.agc": test % ('Mid from "mid"', "a", "Mid.mid() == 1"),
        "b_test.agc": test % ('Mid from "mid"', "b", "Mid.mid() == 2"),
        "c_test.agc": test % ('Low from "low"', "c", "Low.low() == 1")})
    names = ["a.agc", "b.agc", "a_test.agc", "b_test.agc", "c_test.agc"]
    passed = [5]
    assert ask(tmp_path, "kept", "check", *names).code == 0
    for name, old, new in (
        ("mid.agc", "  Low.low()", '  "x"'), ("mid.agc", '  "x"', "  Low.low()"), ("low.agc", "  1\n", '  "a"\n'),
        ("low.agc", '"a"', "2"), ("low.agc", "= 1000 *", "= -1000 *"), ("low.agc", "= -1000 *", "= 1000 *"),
    ):
        edit(tmp_path / name, old, new)
        for given in (names, names[2:], names[:2], names[3:4]):
            report = kept_as_alone(tmp_path, given)
            if given == names:
                passed.append(sum(entry["ok"] for entry in report["files"]))
    assert passed == [5, 1, 5, 0, 5, 5, 5]


def codes_over_edits(root, names, edits):
    """How many files of `names` fail and with which codes, before any edit and after each, over one kept cache; the
    last file is also checked by itself after each run."""
    found = []
    for name, old, new in (("", "", ""), *edits):
        if name:
            edit(root / name, old, new)
        for given in (names, names, names[-1:]):
            report = kept_as_alone(root, given)
            if given == names:
                codes = {entry["diagnostic"]["code"] for entry in report["files"] if "diagnostic" in entry}
                counted = (sum(not entry["ok"] for entry in report["files"]), sorted(codes))
        found.append(counted)
    return found


def test_a_module_block_with_a_bad_body_is_reported_until_it_is_mended(tmp_path):
    use = 'import Lib from "lib"\n\ndef %s() -> Int = Lib.%s\n'
    lay_out(tmp_path, {
        "lib.agc": "module Net\n  def ping() -> Int\n    1\n  end\nend\n\ndef other() -> Int\n  2\nend\n",
        "a.agc": use % ("a", "Net.ping()"), "b.agc": use % ("b", "other()")})
    found = codes_over_edits(tmp_path, ["a.agc", "b.agc"], [("lib.agc", "    1\n", '    "x"\n'), ("lib.agc", '"x"', "3")])
    assert found == [(0, []), (2, ["CHECK-TYPE-MISMATCH"]), (0, [])]


def test_a_derivation_that_fails_for_one_field_type_is_reported_through_a_middle_module(tmp_path):
    lay_out(tmp_path, {
        "orm.agc": "@Derivation(total)\ndef total[T](value: T) -> Int\n  sum = 0\n  comptime for field in T.members\n"
                   "    sum += value[field]\n  end\n\n  sum\nend\n",
        "box.agc": 'import Orm from "orm"\n\n@Derive(Orm.total)\nstruct Box[A]\n  a: A\nend\n',
        "mid.agc": 'import B from "box"\n\ndef mid() -> Int\n  B.Box(a: 1).total\nend\n',
        **{"%s.agc" % name: 'import Mid from "mid"\n\ndef %s() -> Int = Mid.mid()\n' % name for name in "ab"}})
    found = codes_over_edits(tmp_path, ["a.agc", "b.agc"], [("mid.agc", "a: 1", 'a: "x"'), ("mid.agc", '"x"', "2")])
    assert found == [(0, []), (2, ["CHECK-TYPE-MISMATCH"]), (0, [])]


def test_a_style_problem_of_a_shared_module_is_reported_until_it_is_mended(tmp_path):
    lay_out(tmp_path, {
        "agentica.toml": 'name = "styled"\n\n[style]\nblank_line_after_end = true\n',
        "lib.agc": "def lib(n: Int) -> Int\n  if n > 1\n    return 1\n  end\n\n  n\nend\n",
        **{"%s.agc" % name: 'import Lib from "lib"\n\ndef %s() -> Int = Lib.lib(1)\n' % name for name in "ab"}})
    found = codes_over_edits(tmp_path, ["a.agc", "b.agc"], [("lib.agc", "end\n\n  n", "end\n  n"),
                                                            ("lib.agc", "end\n  n", "end\n\n  n")])
    assert found == [(0, []), (2, ["CHECK-BLANK-LINE-AFTER-END"]), (0, [])]


def test_style_problems_of_shared_modules_are_reported_in_the_order_of_each_file(tmp_path):
    """Which problem a file gives is the first one in its own order of imports, and a type problem comes before."""
    use = 'def %s() -> Int = 1 + %s\n'
    gap = "def %s(n: Int) -> Int\n  if n > 1\n    return 1\n  end\n  n\nend\n"
    first, second = 'import Gap from "gap"\n', 'import Wide from "wide"\n'
    lay_out(tmp_path, {
        "agentica.toml": 'name = "styled"\n\n[style]\nblank_line_after_end = true\nmax_line_width = 60\n',
        "real/gap.agc": gap % "gap", "real/wide.agc": "# %s\ndef wide(n: Int) -> Int = n\n" % ("x" * 80),
        "real/typed.agc": gap % "typed" + '\ndef bad() -> Int = "x"\n',
        "real/block.agc": "module Net\n  def ping() -> Int\n    1\n  end\nend\n" + "# note\n",
        "real/a.agc": first + second + "\n" + use % ("a", "Gap.gap(1) + Wide.wide(1)"),
        "real/b.agc": second + first + "\n" + use % ("b", "Gap.gap(1) + Wide.wide(1)"),
        "real/c.agc": second + "\n" + use % ("c", 'Wide.wide("x")'),
        "real/d.agc": first + "\n" + use % ("d", "Gap.gap(1)") + "\n" + gap % "own",
        "real/e.agc": first + 'import Typed from "typed"\n\n' + use % ("e", "Gap.gap(1) + Typed.typed(1)"),
        "real/f.agc": 'import A from "a"\nimport D from "d"\n\n' + use % ("f", "A.a() + D.d()"),
        "real/g.agc": 'import {Net} from "block"\n' + second + "\n" + use % ("g", "Net.ping() + Wide.wide(1)"),
        "real/h.agc": "def h() -> Int = 1\n"})
    folder = "real"
    if POSIX_PYTHON:
        folder = "way"
        (tmp_path / folder).symlink_to("real")
    names = ["%s/%s.agc" % (folder, name) for name in ("gap", "a", "b", "c", "d", "e", "f", "g", "h", "typed", "block", "wide")]
    for given in (names, names[::-1], names[1:9], names[1:9][::-1], names[2:4], names[5:8]):
        report = together_as_alone(tmp_path, given)
        assert [entry["file"] for entry in report["files"] if entry["ok"]] == [name for name in given if "/h." in name]
    if folder == "way":
        # Alone, the root is named through the link and what it imports by its real path, so these are two problems.
        gap, importer = together_as_alone(tmp_path, names[:2])["files"]
        assert [entry["diagnostic"]["file"].split("/")[-2:] for entry in (gap, importer)] == [["way", "gap.agc"], ["real", "gap.agc"]]


@host_only(not POSIX_PYTHON, "a symbolic link needs no privilege on a POSIX system")
@pytest.mark.parametrize("good,bad,refused", [
    ("def gap() -> Int = 1\n", "def gap() -> Int = 1\n\n# %s\n" % ("x" * 80), "CHECK-LINE-TOO-LONG"),
    ("def gap() -> Int\n  if 1 > 2\n    return 1\n  end\n\n  2\nend\n",
     "def gap() -> Int\n  if 1 > 2\n    return 1\n  end\n  2\nend\n", "CHECK-BLANK-LINE-AFTER-END"),
    ('def gap() -> String\n  format("a%3d", 1)\nend\n',
     "def gap() -> String\n  format(<<~T, 1)\n    a %3d\n    b\n  T\nend\n", "CHECK-FORMAT-LITERAL"),
])
def test_two_files_with_one_name_are_told_apart(tmp_path, good, bad, refused):
    """`way/../gap.agc` is real/gap.agc, and its name with no `..` is that of the other file, gap.agc."""
    use = 'import Gap from "%s"\n\ndef %s() -> String = Gap.gap().to_s\n'
    lay_out(tmp_path, {"agentica.toml": 'name = "p"\n\n[style]\nmax_line_width = 60\nblank_line_after_end = true\n',
                       "real/sub/x.agc": "def x() -> Int = 1\n", "real/use.agc": use % ("gap", "u"),
                       "real/too.agc": use % ("gap", "v")})
    (tmp_path / "way").symlink_to("real/sub")
    linked, plain = "way/../gap.agc", "gap.agc"
    for texts in ((good, bad), (bad, good)):
        lay_out(tmp_path, {"real/gap.agc": texts[0], "gap.agc": texts[1]})
        # The entry of real/gap.agc is made first, by its importers.
        kept_as_alone(tmp_path, ["real/use.agc", "real/too.agc"])
        for given in ([linked, plain], [plain, linked], [linked, "real/use.agc"], ["real/use.agc", linked], [plain]):
            report = kept_as_alone(tmp_path, given)
            wrong = ({plain} if texts[1] == bad else {linked, "real/use.agc"}) & set(given)
            assert {entry["file"] for entry in report["files"] if not entry["ok"]} == wrong
            if wrong and len(given) > 1:
                together_as_alone(tmp_path, given)
            assert all(entry["diagnostic"]["code"] == refused for entry in report["files"] if "diagnostic" in entry)
        # The root has the name of the file that it imports.
        lay_out(tmp_path, {"real/gap.agc": use % ("../gap", "w")})
        for given in ([plain], [linked], [linked, "real/use.agc"]):
            kept_as_alone(tmp_path, given)


def test_a_problem_reported_at_a_constant_of_a_stub_is_one_of_the_module_that_reads_it(tmp_path):
    """The value of a long constant is not in the stub, so the check of whoever needs it fails in the other file."""
    test = 'import A from "a"\n\ndef test_%s() -> Result[Void] = Test.assert(A.wait() == 1, "no")\n'
    lay_out(tmp_path, {
        "lim.agc": "A_RATHER_LONG_DEFAULT_TIMEOUT = 5\nNO_WAIT = -A_RATHER_LONG_DEFAULT_TIMEOUT\n",
        "a.agc": 'import Lim from "lim"\n\ndef wait() -> Int\n  Task.sleep(Lim.NO_WAIT)\n  1\nend\n',
        "c_test.agc": test % "c", "d_test.agc": test % "d"})
    names = ["a.agc", "c_test.agc", "d_test.agc", "lim.agc"]
    for given in (names, names, ["c_test.agc"], names[1:3]):
        report = kept_as_alone(tmp_path, given)
        assert [entry["file"] for entry in report["files"] if entry["ok"]] == [name for name in given if "lim" in name]


def test_a_group_mends_an_entry_with_a_damaged_constant(tmp_path):
    use = 'import B from "b"\n\ndef %s() -> Int = B.one()\n'
    lay_out(tmp_path, {"b.agc": "LIMIT = 5\n\ndef one() -> Int = LIMIT\n", "c.agc": use % "c", "d.agc": use % "d"})
    assert ask(tmp_path, "b", "check", "c.agc", "d.agc").code == 0
    entry, = (path for path in (tmp_path / "b" / "check").glob("*.chk") if "const LIMIT" in path.read_text())
    whole = entry.read_text()
    entry.write_bytes(sealed(whole.replace("const LIMIT i", "const LIMIT zzz").encode()))
    edit(tmp_path / "c.agc", "def c", "# checked again\ndef c")
    edit(tmp_path / "d.agc", "def d", "# checked again\ndef d")
    assert ask(tmp_path, "b", "check", "c.agc", "d.agc").code == 0
    assert entry.read_text() == whole


def place(link, target):
    """Makes `link` a symbolic link to `target` in its folder (a copy where links need a privilege), or takes it away
    for no target."""
    link.unlink(missing_ok=True)
    if target and POSIX_PYTHON:
        link.symlink_to(target)
    elif target and (link.parent / target).is_file():
        link.write_text((link.parent / target).read_text(encoding="utf-8"), encoding="utf-8")


class RandomProject:
    """Modules that import earlier ones, and tests, whose parts are picked at random: some forms are wrong, or
    right only for some of what they read from another module. No function is written with `=`, since a file with one
    has no stub in the cache. Beside them, files whose text stays while what they mean changes (AROUND)."""

    PARTS = {
        "base": ["5", "0", "7", '"text"'],
        "long": ["1000 * 60 * 60 * 24 + 1000", "-A_RATHER_LONG_NAME_OF_A_BASE", "A_RATHER_LONG_NAME_OF_A_BASE + 100000"],
        "field": ["Int", "Int", "String"],
        "default": ["1", "1", "1", "{up}.A_RATHER_LONG_NAME_OF_A_BASE", "{up}.LONG_VALUE"],
        "sleep": ["{up}.LONG_VALUE", "1", "{up}.A_RATHER_LONG_NAME_OF_A_BASE", "LONG_VALUE", "-1"],
        "waited": ["n", "n * 2", '"x"'],
        "plain": ["n + 1", "n + 2", "n + 1", "n * 3", "n + 4", 'n + "a"'],
        "call": ["{up}.plain(1)", "{up}.waits(2)", "{up}.shown().size", "{up}.given()", "{up}.plain(1)", '{up}.plain("x")'],
        "row": ["{up}.members(Row(a: VALUE))", "{up}.members({up}.Row(a: 1))", "{up}.coded(Row(a: VALUE))",
                "{up}.names(Row(a: VALUE))", '"none"'],
        "unused": ["", "", "", "", "", "", "  extra = 1\n"],
        "template": ["value[field] + 1", "value[field]"],
        "note": ["", "", "# " + "x" * 80 + "\n"],
        "gap": ["\n", "\n", ""],
    }
    TEXT = """{imports}{note}A_RATHER_LONG_NAME_OF_A_BASE = {base}
LONG_VALUE = {long}

struct Row
  a: {field}
end

def plain(n: Int) -> Int
  {plain}
end

def given(n: Int = {default}) -> Int
  if n > 9
    return 9
  end
{gap}  n
end

def waits(n: Int) -> Int
{unused}  Task.sleep({sleep})
  {waited}
end

def calls() -> Int
  {call}
end

def shown() -> String
  {row}
end

def coded[T](value: T) -> String
  JSON.encode(value)
end

def names[T](value: T) -> String
  members(value)
end

def members[T](value: T) -> String
  out: List[String] = []
  comptime for field in T.members
    out = out.push("#{{{template}}}")
  end

  out.join(",")
end
"""
    TEST = """import M from "{module}"

def test_{name}() -> Result[Void] = Test.assert(M.{asked}, "no")
"""
    ASKED = ["plain(1) == 2", "calls() == 1", "waits(1) == 1", 'shown() == "2"', "given() == 1",
             'members(M.Row(a: 1)) == "2"', "given()"]

    # What `around.agc` reaches: a link, a library that the project may have in place of the one of AGENTICA_PATH, and
    # a file under a manifest that may be there. The first form of each is right.
    AROUND = {
        "link": ["one.agc", "two.agc", "", "around.agc", "sub/wide.agc"],
        "library": ["", '"a"', "2"],
        "style": ["", "\n[style]\nmax_line_width = 75\n", "\n[style]\nblank_line_after_end = true\n",
                  "\n[style]\nblank_line_after_end = true\nmax_line_width = 75\n"],
        "nested": ['name = "nested"\n', ""],
        "both": ["ok()\n", "Task.sleep(1)\n", ""],
    }
    VALUE = "def value() -> %s\n  %s\nend\n"
    FIXED = {
        "one.agc": VALUE % ("Int", "1"), "two.agc": VALUE % ("String", '"b"'),
        "libs/some/pick.agc": VALUE % ("Int", "3"), "sub/wide.agc": VALUE % ("Int", "4 # " + "x" * 80),
        "around.agc": 'import Link from "link"\nimport Pick from "pkg/some/pick"\nimport Wide from "sub/wide"\n\n'
                      "def sum() -> Int\n  Link.value() + Pick.value() + Wide.value()\nend\n",
        "over.agc": 'import Around from "around"\n\ndef over() -> Int\n  Around.sum()\nend\n',
    }

    def __init__(self, root, seed):
        self.root, self.random = root, random.Random(seed)
        count = self.random.randint(3, 5)
        self.modules = {"m%d.agc" % at: {part: self.pick(part) for part in self.PARTS} for at in range(count)}
        self.ups = {name: self.random.randrange(at) if at else None for at, name in enumerate(self.modules)}
        self.tests = {"t%d_test.agc" % at: (self.random.randrange(count), self.random.choice(self.ASKED))
                      for at in range(self.random.randint(2, 3))}
        self.around = {part: forms[0] for part, forms in self.AROUND.items()}
        self.names = [*self.modules, "one.agc", "sub/wide.agc", "around.agc", "over.agc", "both.agc", "both_test.agc",
                      *self.tests]
        self.variables = {"AGENTICA_PATH": str(root / "libs")}
        lay_out(root, self.FIXED)
        self.write()

    def pick(self, part, plain=0.93):
        """The first form of a part, which is right everywhere, with the chance `plain`; else any."""
        forms = self.PARTS[part]
        return forms[0] if self.random.random() < plain else self.random.choice(forms)

    def write(self):
        for name, parts in self.modules.items():
            up = self.ups[name]
            value = '"x"' if parts["field"] == "String" else "1"
            filled = {part: form.replace("{up}.", "Up." if up is not None else "").replace("VALUE)", value + ")")
                      if part in ("row", "default", "sleep", "call") else form for part, form in parts.items()}
            if up is None and "calls" not in filled["call"]:
                filled["call"] = "1"
            uses = any("Up." in form for form in filled.values())
            imports = 'import Up from "m%d"\n\n' % up if uses else ""
            lay_out(self.root, {name: self.TEXT.format(imports=imports, **filled)})
        for name, (module, asked) in self.tests.items():
            lay_out(self.root, {name: self.TEST.format(module="m%d" % module, name=name[:2], asked=asked)})
        around = self.around
        returns = "Result[Void]" if around["both"].startswith("ok") else "Void"
        lay_out(self.root, {"agentica.toml": 'name = "random"\n' + around["style"],
                            "both.agc": "def test_both() -> %s\n  %send\n" % (returns, around["both"] or 'puts("a")\n')})
        optional = {"agc_libs/some/pick.agc": around["library"] and self.VALUE % ("Int", around["library"]),
                    "sub/agentica.toml": around["nested"]}
        for name, text in optional.items():
            (self.root / name).unlink(missing_ok=True)
            if text:
                lay_out(self.root, {name: text})
        place(self.root / "link.agc", around["link"])
        # The same file, read as a module and as a test.
        place(self.root / "both_test.agc", "both.agc")

    def edit(self):
        if self.random.random() < 0.4:
            part = self.random.choice(list(self.AROUND))
            forms = self.AROUND[part]
            self.around[part] = forms[0] if self.random.random() < 0.5 else self.random.choice(forms)
        for _ in range(self.random.randint(0, 2)):
            if self.random.random() < 0.15:
                name = self.random.choice(list(self.tests))
                self.tests[name] = (self.tests[name][0], self.random.choice(self.ASKED))
            else:
                part = self.random.choice(list(self.PARTS))
                self.modules[self.random.choice(list(self.modules))][part] = self.pick(part, 0.4)
        self.write()

    def some_files(self):
        """Any files, or only those near the end, which read the others: the group has those from the cache."""
        names = self.names if self.random.random() < 0.5 else self.names[len(self.modules) - 1:]
        names = self.random.sample(names, self.random.randint(1, len(names)))
        # A second name of a file is no second file for `check`.
        return [name for name in names if name != "both_test.agc" or "both.agc" not in names]


def random_edits_answer_as_alone(root, seed, steps):
    """How many files passed and failed over the steps of one project."""
    project = RandomProject(root, seed)
    passed = failed = 0
    for _ in range(steps):
        report = kept_as_alone(root, project.some_files(), **project.variables)
        passed += len(report["files"]) - report["failed"]
        failed += report["failed"]
        project.edit()
    return passed, failed


@pytest.mark.parametrize("seed", [7, 19, 27])
def test_random_edits_over_one_cache_answer_as_each_file_alone(tmp_path, seed):
    passed, failed = random_edits_answer_as_alone(tmp_path, seed, 6)
    assert passed and failed


@pytest.mark.slow
@pytest.mark.parametrize("seed", range(100, 120))
def test_many_random_edits_over_one_cache_answer_as_each_file_alone(tmp_path, seed):
    random_edits_answer_as_alone(tmp_path, seed, 15)


class BrokenProject:
    """Modules in two folders and one of a library that import each other in any order, most of them right, where a few
    at a time have one problem or two of any stage. An edit breaks or mends one, or changes the manifest."""

    ROW = 'import Kit from "{kit}"\n\nstruct Row\n  a: String\nend\n\n%s\n\n'
    # What each form changes of a right module: the part of TEXT and what stands there.
    FORMS = {
        "type": ("body", '"x"'), "name": ("body", "nope(1)"), "private": ("body", "{up}.hidden()"),
        "member": ("body", "{up}.gone()"), "unused": ("body", "a = 1\n  2"), "parse": ("body", "1 +"),
        "lex": ("body", '"a'), "late": ("last", '\ndef last() -> Int = "x"\n'), "twice": ("last", "\ndef calls() -> Int = 1\n"),
        "constant": ("top", 'BAD = 1 + "a"\n\n'), "signature": ("top", "struct Bad\n  a: Nope\nend\n\n"),
        "missing": ("top", 'import Gone from "gone"\n\n'), "listed": ("top", 'import {{gone}} from "{path}"\n\n'),
        "cycle": ("top", 'import Last from "{last}"\n\n'), "idle": ("top", 'import Idle from "{path}"\n\n'),
        "wide": ("top", "# " + "x" * 80 + "\n"), "host": ("top", "host module Panel\n  def show() -> Void\nend\n\n"),
        "main": ("last", "\ndef main() -> Int = 1\n"), "renamed": ("value", "valued"),
        "other": ("result", "String"), "block": ("top", 'module Net\n  def ping() -> Int = "x"\nend\n\n'),
        "instance": ("top", ROW % 'def row() -> Int = Kit.total(Row(a: "x"))'),
        "derived": ("top", ROW.replace("struct", "@Derive(Kit.total)\nstruct") % 'def row() -> Int = Row(a: "x").total'),
    }
    # A right file whose template fails for the rows of the last two forms.
    KIT = """@Derivation(total)
def total[T](value: T) -> Int
  sum = 0
  comptime for field in T.members
    sum += value[field]
  end

  sum
end
"""
    TEXT = """{imports}{top}def {value}(n: Int) -> {result}
  {body}
end

def calls() -> Int
  {calls}
end
{last}
private

def hidden() -> Int = 1
"""
    MANIFESTS = ['name = "broken"\n', 'name = "broken"\n\n[style]\nmax_line_width = 60\n', "name = \n"]

    def __init__(self, root, seed):
        self.root, self.random = root, random.Random(seed)
        self.names = ["m0.agc", "in/m1.agc", "agc_libs/foo/m2.agc", "m3.agc", "in/m4.agc", "m5.agc", "in/m6.agc", "m7_test.agc",
                      "m8_test.agc"]
        self.ups = [self.random.sample(range(at), min(at, self.random.randint(1, 3))) for at in range(len(self.names))]
        # The module of the library imports nothing.
        self.ups[2] = []
        # The two tests are a group of their own, which meets the same modules in another order.
        self.ups[8] = self.ups[7][::-1]
        self.forms = [[] for _ in self.names]
        self.manifest = self.MANIFESTS[0]
        self.write()

    def path(self, at, target):
        """How the file `at` writes the import of `target`."""
        if target == 2:
            return "pkg/foo/m2"
        up = "../" if self.names[at].startswith("in/") else ""
        return up + self.names[target].removesuffix(".agc")

    def write(self):
        lay_out(self.root, {"agentica.toml": self.manifest, "kit.agc": self.KIT})
        for at, name in enumerate(self.names):
            ups = self.ups[at]
            parts = {"imports": "".join('import M%d from "%s"\n' % (up, self.path(at, up)) for up in ups) + "\n" * bool(ups),
                     "calls": " + ".join(["1", *("M%d.value(1)" % up for up in ups)]),
                     "top": "", "last": "", "value": "value", "result": "Int", "body": "n"}
            for form in self.forms[at]:
                part, text = self.FORMS[form]
                if ("{path}" in text or "{up}" in text) and not ups:
                    continue
                place = {"path": self.path(at, ups[-1]), "up": "M%d" % ups[-1]} if ups else {}
                kit = "../kit" if name.startswith("in/") else "kit"
                parts[part] = text.format(last=self.path(at, 6), kit=kit, **place)
            if name.endswith("_test.agc"):
                parts["last"] += '\ndef test_calls() -> Result[Void] = Test.assert(calls() > 0, "no")\n'
            lay_out(self.root, {name: self.TEXT.format(**parts)})

    def edit(self):
        if self.manifest == self.MANIFESTS[2] or self.random.random() < 0.15:
            self.manifest = self.random.choice(self.MANIFESTS)
        broken = [at for at, forms in enumerate(self.forms) if forms]
        if len(broken) > 2 or (broken and self.random.random() < 0.4):
            self.forms[self.random.choice(broken)] = []
        else:
            # Most of the breaks are low, where many files reach them.
            at = min(self.random.randrange(len(self.names)), self.random.randrange(len(self.names)))
            self.forms[at] = self.random.sample(list(self.FORMS), self.random.choice([1, 1, 2]))
        self.write()

    def some_files(self):
        if self.random.random() < 0.6:
            return [*self.names, "kit.agc"]
        return self.random.sample([*self.names, "kit.agc"], self.random.randint(2, len(self.names)))


def broken_modules_answer_as_alone(root, seed, steps):
    """The codes that the run over one kept cache gave, and how many files only import a problem, over the steps."""
    project = BrokenProject(root, seed)
    codes, importers = set(), 0
    for _ in range(steps):
        names = project.some_files()
        report = kept_as_alone(root, names, AGENTICA_PATH="")
        cold = ask(root, "none", "--no-cache", "--json", "check", *names, AGENTICA_PATH="")
        assert json.loads(cold.stdout) == report
        codes |= {entry["diagnostic"]["code"] for entry in report["files"] if "diagnostic" in entry}
        importers += sum("imports" in entry for entry in report["files"])
        project.edit()
    return codes, importers


@pytest.mark.parametrize("seed", [1, 3, 4])
def test_files_that_meet_the_problem_of_a_module_answer_as_alone(tmp_path, seed):
    codes, importers = broken_modules_answer_as_alone(tmp_path, seed, 8)
    assert len(codes) > 2 and importers > 4


@pytest.mark.slow
@pytest.mark.parametrize("seed", range(100, 120))
def test_many_files_that_meet_the_problem_of_a_module_answer_as_alone(tmp_path, seed):
    broken_modules_answer_as_alone(tmp_path, seed, 20)


def test_a_style_problem_of_a_module_is_not_that_of_a_file_that_reads_it_as_a_library(tmp_path):
    use = 'import W from "%s"\n\ndef a() -> Int = W.one()\n'
    lay_out(tmp_path, {
        "agentica.toml": 'name = "demo"\n\n[style]\nmax_line_width = 60\n',
        "agc_libs/foo/wide.agc": "def one() -> Int\n  1\nend\n",
        **{"%s.agc" % name: use % "agc_libs/foo/wide" for name in "ac"},
        **{"%s.agc" % name: use % "pkg/foo/wide" for name in "bd"}})
    names = ["agc_libs/foo/wide.agc", "a.agc", "b.agc", "c.agc", "d.agc"]
    assert refused(tmp_path, names)[1] == 0
    edit(tmp_path / "agc_libs/foo/wide.agc", "  1\n", "  # %s\n  1\n" % ("x" * 80))
    report, _ = refused(tmp_path, names)
    assert [entry["ok"] for entry in report["files"]] == [False, True, True, True, True]


def test_a_file_that_another_project_reads_with_other_packages_fails_there_alone(tmp_path):
    """sub/low.agc finds another kit in its own folder than as an import of a.agc, and the two share their entries."""
    kit = "def one() -> %s = %s\n"
    lay_out(tmp_path, {"agc_libs/foo/kit.agc": kit % ("Int", "1"), "sub/agc_libs/foo/kit.agc": kit % ("String", '"x"'),
                       "sub/low.agc": 'import K from "pkg/foo/kit"\n\ndef low() -> Int = K.one()\n',
                       "sub/x.agc": "def x() -> Int = 1\n",
                       "a.agc": 'import L from "sub/low"\n\ndef a() -> Int = L.low()\n'})
    names = ["a.agc", "sub/low.agc", "sub/x.agc"]
    assert refused(tmp_path, names)[1] == 1
    edit(tmp_path / "sub/low.agc", "K.one()", "K.one() + 0")
    report, _ = refused(tmp_path, names)
    assert [entry["ok"] for entry in report["files"]] == [True, False, True]


def test_a_problem_that_only_other_roots_cause_is_not_that_of_a_file(tmp_path):
    """Alone, both.agc has two host modules of one name, and the files that import one of them pass."""
    host = "host module Panel\n  def show() -> Void\nend\n\ndef one() -> Int = 1\n"
    use = 'import A from "%s"\n\ndef a() -> Int = A.one()\n'
    lay_out(tmp_path, {"x.agc": host, "y.agc": host, "a.agc": use % "x", "c.agc": use % "y", "d.agc": use % "y",
                       "both.agc": 'import X from "x"\nimport Y from "y"\n\ndef b() -> Int = X.one() + Y.one()\n'})
    report = together_as_alone(tmp_path, ["a.agc", "both.agc", "c.agc", "d.agc"])
    assert [entry["ok"] for entry in report["files"]] == [True, False, True, True]


def test_a_broken_declaration_is_that_of_the_files_that_meet_it_first(tmp_path):
    """Alone, a.agc has the problem of low.agc, c.agc that of its own declaration and d.agc that of side.agc, which comes
    first there. The `main` of program.agc is no problem of the files that import it, nor is a derivation that only
    another root has a clash with."""
    use = 'import L from "%s"\n\ndef a() -> Int = L.one()\n'
    broken = "def one() -> Int = 1\n\ndef two(a: Void) -> Int = 1\n"
    lay_out(tmp_path, {
        "low.agc": broken, "side.agc": broken, "program.agc": "def one() -> Int = 1\n\ndef main() -> Int = 1\n",
        "value.agc": "def one() -> Int = 1\n\n@Derivation(left)\ndef made[T](value: T) -> Int = 1\n",
        "type.agc": 'def one() -> Int = 1\n\n@Derivation(right)\ndef made[T]() -> Result[T] = error("no")\n',
        "a.agc": use % "low", "b.agc": use % "low", "c.agc": use % "low" + "\ndef two(a: Void) -> Int = 1\n",
        "d.agc": 'import S from "side"\nimport L from "low"\n\ndef a() -> Int = S.one() + L.one()\n',
        "e.agc": use % "program", "f.agc": use % "value", "g.agc": use % "type", "h.agc": use % "type"})
    report = together_as_alone(tmp_path, [*("%s.agc" % name for name in "abcdefgh"), "low.agc", "side.agc"])
    found = {entry["file"]: entry.get("imports", entry["ok"]) for entry in report["files"]}
    assert found == {"a.agc": "low.agc", "b.agc": "low.agc", "c.agc": False, "d.agc": "side.agc", "e.agc": True,
                     "f.agc": True, "g.agc": True, "h.agc": True, "low.agc": False, "side.agc": False}


def roots_kept(root):
    """The files that the cache in `kept` remembers as roots that passed, by the names their entries import."""
    found = [path.read_text(encoding="utf-8") for path in (root / "kept" / "check").glob("*.chk")]
    return sum("\nroot " in text and "\nroot " + "0" * 64 not in text for text in found)


def refused(root, names, **variables):
    """The report of a run over `names` that keeps its cache (kept_as_alone), and how many of them fail in it."""
    report = kept_as_alone(root, names, **variables)
    return report, sum(not entry["ok"] for entry in report["files"])


def refused_after(root, change, *names, **variables):
    """The code that each of `names` gets after `change`, which touches none of the texts they reach; they pass before
    it and are remembered, and they pass again when `back`, what `change` gives, has undone it."""
    names = list(names)
    for given in (names[:1], names):
        assert refused(root, given, **variables)[1] == 0
    assert roots_kept(root) >= len(names)
    back = change()
    assert refused(root, names[:1], **variables)[1] == 1
    report, failed = refused(root, names, **variables)
    assert failed == len(names)
    back()
    assert refused(root, names, **variables)[1] == 0
    return {entry["diagnostic"]["code"] for entry in report["files"] if "diagnostic" in entry}


def moved(path):
    """A change that takes the file `path` away, and gives what puts it back."""
    away = path.with_name(path.name + ".away")

    def change():
        path.rename(away)
        return lambda: away.rename(path)
    return change


def appended(path, text):
    """A change that adds `text` to the file `path`, and gives what undoes it."""
    def change():
        before = path.read_bytes() if path.exists() else None
        path.write_bytes((before or b"") + text.encode())
        return lambda: path.unlink() if before is None else path.write_bytes(before)
    return change


def test_a_native_file_that_goes_away_is_missed_by_the_files_that_use_it(tmp_path):
    systems = "".join('[native.demo.%s]\nfile = "native/demo.bin"\n' % name for name in ("linux", "macos", "windows"))
    lay_out(tmp_path, {"agentica.toml": 'name = "app"\n\n' + systems, "native/demo.bin": "x",
                       "a.agc": NATIVE % "1", "b.agc": NATIVE % "2"})
    assert refused_after(tmp_path, moved(tmp_path / "native" / "demo.bin"), "a.agc", "b.agc") == {"PKG-NATIVE-MISSING"}


def test_a_source_of_a_native_build_that_goes_away_is_missed(tmp_path):
    module_folder(tmp_path)
    lay_out(tmp_path, {"%s.agc" % name: 'import Adder from "adder"\n\ndef sum() -> Int = Adder.add(1, 2)\n'
                       for name in "bc"})
    source = tmp_path / "native" / "adder.c"
    assert refused_after(tmp_path, moved(source), "b.agc", "c.agc") == {"PKG-NATIVE-MISSING"}


def test_a_package_that_changes_behind_the_lock_is_looked_at_again(tmp_path):
    """The hash of the lock covers the modules of the package, and not its manifest."""
    ws = Workspace(tmp_path)
    git = "https://example.test/owner/greeter"
    ws.add_package("greeter", git, {"greet.agc": "def hello() -> Int = 1\n"}, tag="v1.0.0", dependencies={})
    ws.write_manifest({"greeter": dependency(git, tag="v1.0.0")})
    ws.write_lock()
    lay_out(ws.project, {"%s.agc" % name: 'import G from "pkg/greeter/greet"\n\ndef a() -> Int = G.hello()\n'
                         for name in "ab"})
    variables = {"AGENTICA_PATH": "", **ws.cache_variables}
    manifest = ws.deps / "greeter" / "agentica.toml"
    kept = manifest.read_text(encoding="utf-8")

    def newer():
        manifest.write_text(kept.replace('name = "app"', 'name = "app"\nagentica = "99.0.0"'), encoding="utf-8")
        return lambda: manifest.write_text(kept, encoding="utf-8")

    assert refused_after(ws.project, newer, "a.agc", "b.agc", **variables) == {"PKG-AGENTICA-TOO-OLD"}
    extra = appended(ws.deps / "greeter" / "more.agc", "def more() -> Int = 1\n")
    assert refused_after(ws.project, extra, "a.agc", "b.agc", **variables) == {"PKG-HASH-MISMATCH"}


@host_only(not POSIX_PYTHON, "a symbolic link needs no privilege on a POSIX system")
def test_a_file_that_passes_as_a_step_program_may_fail_as_a_module(tmp_path):
    """Only a test may import the test group of the manifest, and the two names are one file."""
    ws = Workspace(tmp_path)
    git = "https://example.test/owner/greeter"
    ws.add_package("greeter", git, {"greet.agc": "def hello() -> Int = 1\n"}, tag="v1.0.0")
    ws.write_manifest({"greeter": {**dependency(git, tag="v1.0.0"), "group": "test"}})
    ws.write_lock()
    lay_out(ws.project, {"lib.agc": 'import G from "pkg/greeter/greet"\n\ndef a() -> Int = G.hello()\n'})
    (ws.project / "steps.agc").symlink_to("lib.agc")
    variables = {"AGENTICA_PATH": "", **ws.cache_variables}
    for name, failed in (("steps.agc", 0), ("lib.agc", 1), ("steps.agc", 0), ("lib.agc", 1)):
        assert refused(ws.project, [name], **variables)[1] == failed


@host_only(not POSIX_PYTHON, "a symbolic link needs no privilege on a POSIX system")
def test_a_file_that_passes_as_a_module_may_fail_as_a_test_file(tmp_path):
    lay_out(tmp_path, {"base.agc": "def one() -> Int = 1\n",
                       "both.agc": 'import B from "base"\n\ndef test_a() -> Int = B.one()\n'})
    (tmp_path / "both_test.agc").symlink_to("both.agc")
    for name, failed in (("both.agc", 0), ("both_test.agc", 1), ("both.agc", 0), ("both_test.agc", 1)):
        assert refused(tmp_path, [name])[1] == failed


def test_a_manifest_in_a_folder_that_goes_away_gives_its_files_the_style_of_the_project(tmp_path):
    lay_out(tmp_path, {"agentica.toml": 'name = "app"\n\n[style]\nmax_line_width = 60\n',
                       "sub/agentica.toml": 'name = "sub"\n', "sub/wide.agc": "# %s\ndef one() -> Int = 1\n" % ("x" * 80),
                       **{"%s.agc" % name: 'import W from "sub/wide"\n\ndef a() -> Int = W.one()\n' for name in "ab"}})
    change = moved(tmp_path / "sub" / "agentica.toml")
    assert refused_after(tmp_path, change, "a.agc", "b.agc") == {"CHECK-LINE-TOO-LONG"}


@pytest.mark.parametrize("damage", ["import", "root", "interface", "imports of the root", "half", "format"])
def test_a_damaged_entry_of_a_root_never_says_that_it_passes(tmp_path, damage):
    lay_out(tmp_path, {"low.agc": "def low() -> Int = 1\n", "two.agc": 'def low() -> String = "a"\n',
                       "mid.agc": 'import Low from "low"\n\ndef mid() -> Int = Low.low()\n',
                       "a.agc": 'import Mid from "mid"\n\ndef a() -> Int = Mid.mid()\n',
                       "b.agc": 'import Mid from "mid"\n\ndef b() -> Int = Mid.mid()\n'})
    names = ["a.agc", "b.agc"]
    assert refused(tmp_path, names)[1] == 0
    (tmp_path / "low.agc").write_text((tmp_path / "two.agc").read_text())
    changes = {
        "import": lambda text: sealed(text.replace("\nimport low.agc", "").encode()).decode(),
        "root": lambda text: re.sub(r"\nroot .{8}", "\nroot ffffffff", text),
        "interface": lambda text: re.sub(r"\nface .{8}", "\nface ffffffff", text),
        "imports of the root": lambda text: sealed(text.replace("\nimport mid.agc", "").encode()).decode(),
        "half": lambda text: text[:-len(text) // 3],
        "format": lambda text: text.replace("agentica-check-8", "agentica-check-7"),
    }
    entries = list((tmp_path / "kept" / "check").glob("*.chk"))
    changed = 0
    for path in entries:
        text = path.read_text(encoding="utf-8")
        path.write_text(changes[damage](text), encoding="utf-8")
        changed += path.read_text(encoding="utf-8") != text
    assert changed
    assert refused(tmp_path, names)[1] == 2
    assert refused(tmp_path, names[:1])[1] == 1


@pytest.mark.parametrize("old,new", [("\nimport base.agc", ""), ("\nimport base.agc", "\nimport pkg/ab")])
def test_a_damaged_import_in_an_entry_is_a_miss_and_is_mended(tmp_path, old, new):
    lay_out(tmp_path, {"base.agc": "def one() -> Int = 1\n",
                       **{"%s.agc" % name: 'import B from "base"\n\ndef a() -> Int = B.one()\n' for name in "ab"}})
    names = ["a.agc", "b.agc"]
    assert refused(tmp_path, names)[1] == 0
    whole = {path: path.read_text(encoding="utf-8") for path in (tmp_path / "kept" / "check").glob("*.chk")}
    for path, text in whole.items():
        path.write_text(text.replace(old, new), encoding="utf-8")
    assert sum(path.read_text(encoding="utf-8") != text for path, text in whole.items()) == 2
    assert refused(tmp_path, names)[1] == 0
    assert {path: path.read_text(encoding="utf-8") for path in whole} == whole


def test_projects_of_a_workspace_with_two_versions_of_a_package_are_checked_apart(tmp_path):
    git = "https://example.test/owner/greeter"
    (tmp_path / "agentica.toml").write_text(
        '[workspace]\nrepository = "https://example.test/owner/all"\nmembers = ["one/project", "two/project"]\n')
    for name, result, tag in (("one", "String", "v1.0.0"), ("two", "Int", "v2.0.0")):
        ws = Workspace(tmp_path / name)
        body = {"String": '"a"', "Int": "1"}[result]
        ws.add_package("greeter", git, {"greet.agc": "def hello() -> %s = %s\n" % (result, body)}, tag=tag)
        ws.write_manifest({"greeter": dependency(git, tag=tag)}, "\n[style]\nmax_line_width = 60\n")
        ws.write_lock()
        use = 'import Greet from "pkg/greeter/greet"\n\ndef %s() -> %s = Greet.hello()\n'
        lay_out(ws.project, {"a.agc": use % ("a", "String"), "b.agc": use % ("b", "Int"), "c.agc": use % ("c", result),
                             "long.agc": "# %s\n\ndef one() -> Int = 1\n" % ("x" * 80),
                             "uses_long.agc": 'import L from "long"\n\ndef a() -> Int = L.one()\n'})
    names = ["%s/project/%s.agc" % (name, file) for file in ("a", "b", "c", "long", "uses_long") for name in ("one", "two")]
    report = together_as_alone(tmp_path, names, AGENTICA_PATH="", **ws.cache_variables)
    passing = [["one/project/a.agc", "one/project/c.agc"], ["two/project/b.agc", "two/project/c.agc"]]
    assert sorted(entry["file"] for entry in report["files"] if entry["ok"]) == sum(passing, [])
    found = batches(tmp_path, names, AGENTICA_PATH="", **ws.cache_variables)
    assert [passed for passed, _ in found] == passing


def test_files_that_use_a_native_package_are_checked_together(tmp_path):
    ws = Workspace(tmp_path)
    path_dependency(ws)
    use = 'import Adder from "pkg/adder/adder"\n\ndef sum() -> Int = Adder.add(1, %s)\n'
    lay_out(ws.project, {"a.agc": use % "2", "b.agc": use % '"b"'})
    names = ["project/%s.agc" % name for name in ("a", "b", "main")]
    found = {"AGENTICA_PATH": "", **ws.cache_variables}
    together_as_alone(tmp_path, names, **found)
    assert batches(tmp_path, names, **found) == [[["project/a.agc", "project/main.agc"], ["project/b.agc"]]]


@host_only(not POSIX_PYTHON, "a symbolic link needs no privilege on a POSIX system")
def test_a_link_is_checked_in_the_project_of_its_file(tmp_path):
    lay_out(tmp_path, {**project("one", "100"), **project("two", "7")})
    (tmp_path / "one" / "link.agc").symlink_to(tmp_path / "two" / "a.agc")
    (tmp_path / "one" / "same.agc").symlink_to("b.agc")
    names = ["one/a.agc", "one/link.agc", "two/b.agc", "one/same.agc", "one/c.agc"]
    together_as_alone(tmp_path, names)
    # A second name of a file that was named already is no second file.
    assert ask(tmp_path, "b", "check", "one/same.agc", "one/b.agc", "one/a.agc").stdout == "check ok: 2 files\n"
    assert batches(tmp_path, names) == [[["one/a.agc", "one/same.agc"], ["one/c.agc"]],
                                        [["one/link.agc", "two/b.agc"], []]]


def test_each_file_past_the_expansion_limit_through_one_instance_is_reported(tmp_path):
    """The instance is checked once in a group and its problem names one function, so another file that goes past the
    limit with it must not pass there."""
    lib = ("struct One\n  a: Int\nend\n\nstruct Wide\n" + "".join("  f%d: Int\n" % at for at in range(30)) + "end\n\n"
           + wide_template("leaf", "total") + wide_template("left", "total + leaf(v)")
           + wide_template("right", "total + leaf(v)"))
    loops = "".join("  comptime for a in L.%s.members\n    total += %d\n  end\n\n" % (name, at)
                    for name, count in (("Wide", 961), ("One", 29)) for at in range(count))
    use = 'import L from "lib"\n\ndef g() -> Int\n  total = 0\n%s  total + L.left(1) + L.right(1)\nend\n'
    lay_out(tmp_path, {"lib.agc": lib, "a.agc": use % loops, "b.agc": use % loops, "c.agc": use % ""})
    names = ["a.agc", "b.agc", "c.agc", "lib.agc"]
    alone = {("json", name): ask(tmp_path, "alone", "--json", "check", name) for name in names}
    report = compare_with_single_runs(tmp_path, names, {"json": ask(tmp_path, "b", "--json", "check", *names)}, alone)
    assert [entry["ok"] for entry in report["files"]] == [False, False, True, True]


def wide(name, count):
    """A module of `count` functions that import nothing."""
    return "\n".join("def %s%d(n: Int, text: String) -> String\n  m = n + %d\n  text + m.to_s\nend\n" % (name, i, i)
                     for i in range(count))


def steps(root, build, broken, *names, verb="check"):
    """The VM steps of `verb` for `names`, which are the same on every run: those of the front end, which takes the most
    of the processes of the run."""
    if "trace off" in run(cli() + ["--version"], env=vm_environment(), cwd=root).stdout:
        skip(SKIP_BUILD, "the CLI was built with TRACE=0")
    trace = root / "trace"
    done = ask(root, build, verb, *names, AGENTICA_VM_TRACE="profile", AGENTICA_VM_TRACE_FILE=str(trace))
    assert done.code == int(bool(broken))
    found = re.findall(r"profile total .*?steps=(\d+)", trace.read_text(encoding="utf-8"))
    trace.unlink()
    return max(map(int, found))


@pytest.mark.parametrize("broken", ["", "type", "style"])
def test_a_module_that_many_files_import_is_checked_once(tmp_path, broken):
    """Counted in VM steps, which are the same on every run: a broken module that all import costs each importer little
    more than a warm check, not the parse and the check of everything it imports. When the problem is one of style, the
    importers cost what they do with none."""
    bad = 'def bad() -> Int = %s\n' % ('"a"' if broken == "type" else "1")
    if broken == "style":
        bad += "# " + "x" * 200 + "\n"
    lay_out(tmp_path, {
        "agentica.toml": 'name = "many"\n\n[style]\nmax_line_width = 119\n',
        "low.agc": bad, "big.agc": 'import Low from "low"\n\ndef low() -> Int = Low.bad()\n\n' + wide("f", 600),
        **{"u%d.agc" % i: 'import B from "big"\n\ndef u() -> String = B.f%d(1, "a")\n' % i for i in range(8)}})
    one = steps(tmp_path, "one", broken, "u0.agc")
    many = steps(tmp_path, "many", broken, *("u%d.agc" % i for i in range(8)))
    assert many < (4 if broken == "type" else 2) * one, (one, many)


@pytest.mark.parametrize("old,new", [
    ("  1\n", '  "a"\n'), ("  1\n", "  nope(1)\n"), ("  1\n", "  1 +\n"), ("Idle.idle()", "2"),
    ("  1\n", "  # %s\n  1\n" % ("x" * 80)),
], ids=["type", "name", "parse", "unused import", "style"])
def test_an_error_in_a_shared_module_is_found_once(tmp_path, old, new):
    """Counted in VM steps. After an edit that breaks a module that all import, a run costs a small part of the first
    one; with an empty cache, little more than with no error."""
    lay_out(tmp_path, {
        "agentica.toml": 'name = "shared"\n\n[style]\nmax_line_width = 70\n', "idle.agc": "def idle() -> Int = 2\n",
        "low.agc": 'import Idle from "idle"\n\n' + wide("g", 100)
                   + "\ndef low() -> Int\n  1\nend\n\ndef used() -> Int\n  Idle.idle()\nend\n",
        **{"u%d.agc" % i: 'import Low from "low"\n\ndef low() -> Int = Low.low()\n\n' + wide("f", 60)
           for i in range(20)}})
    names = ["low.agc", *("u%d.agc" % i for i in range(20))]
    first = steps(tmp_path, "b", False, *names)
    edit(tmp_path / "low.agc", old, new)
    assert steps(tmp_path, "b", True, *names) < first / 3
    assert steps(tmp_path, "empty", True, *names) < first * 1.25
    # The importers alone: the run finds the module broken by itself.
    assert steps(tmp_path, "b", True, *names[1:]) < first * 1.25


def test_a_broken_declaration_in_a_shared_module_is_found_once(tmp_path):
    """Counted in VM steps. A run costs no more than one with no error, after an edit and with an empty cache: the files
    that reach the declaration are not checked alone."""
    mids = range(10)
    lay_out(tmp_path, {
        "low.agc": "def low() -> Int = 1\n",
        **{"m%d.agc" % i: 'import Low from "low"\n\ndef low() -> Int = Low.low()\n\n' + wide("f", 60) for i in mids},
        **{"u%d.agc" % i: "".join('import M%d from "m%d"\n' % (at, at) for at in mids) + "\ndef u() -> Int = "
           + " + ".join("M%d.low()" % at for at in mids) + "\n" for i in range(40)}})
    names = ["low.agc", *("m%d.agc" % i for i in mids), *("u%d.agc" % i for i in range(40))]
    first = steps(tmp_path, "b", False, *names)
    edit(tmp_path / "low.agc", "= 1\n", "= 1\n\ndef two(a: Void) -> Int = 1\n")
    assert steps(tmp_path, "b", True, *names) < first * 1.25
    assert steps(tmp_path, "empty", True, *names) < first * 1.25
    # The importers alone: the run finds the module broken by itself.
    assert steps(tmp_path, "b", True, *names[1:]) < first * 1.25


def test_files_that_do_not_have_the_problem_leave_the_search_for_the_others_on(tmp_path):
    """Counted in VM steps. The derivations clash in the files that import both modules, and the first two files that
    reach type.agc, where the group reports it, import no other."""
    lay_out(tmp_path, {
        "value.agc": "def one() -> Int = 1\n\n@Derivation(left)\ndef made[T](value: T) -> Int = 1\n",
        "type.agc": "def one() -> Int = 1\n",
        "mid.agc": 'import V from "value"\nimport T from "type"\n\ndef low() -> Int = V.one() + T.one()\n\n'
                   + wide("f", 600),
        **{"t%d.agc" % i: 'import T from "type"\n\ndef t() -> Int = T.one()\n' for i in range(2)},
        **{"u%d.agc" % i: 'import M from "mid"\n\ndef u() -> Int = M.low()\n' for i in range(40)}})
    names = ["value.agc", "t0.agc", "t1.agc", *("u%d.agc" % i for i in range(40))]
    first = steps(tmp_path, "b", False, *names)
    edit(tmp_path / "type.agc", "= 1\n", '= 1\n\n@Derivation(right)\ndef made[T]() -> Result[T] = error("no")\n')
    assert steps(tmp_path, "empty", True, *names) < first * 1.25


def test_a_table_of_constants_costs_the_same_for_a_large_type(tmp_path):
    """Counted in VM steps. The check of a constant walks a type once, not once for each row."""
    rows = "ROWS = [\n" + "".join("  Kind.C%d(%d),\n" % (i % 4, i) for i in range(600)) + "]\n\nenum Kind\n"
    lay_out(tmp_path, {"k%d.agc" % cases: rows + "".join("  C%d(Int)\n" % i for i in range(cases)) + "end\n\n"
                       + "def size() -> Int = ROWS.size\n" for cases in (4, 200)})
    small, large = (steps(tmp_path, "b%d" % cases, False, "k%d.agc" % cases) for cases in (4, 200))
    assert large < 2 * small, (small, large)


def test_files_that_did_not_change_are_not_checked_again(tmp_path):
    """A run with nothing changed costs little beside the first one, also for one file, and an edit of a module costs
    the check of the files that reach it again and not of the others."""
    lay_out(tmp_path, {
        "low.agc": "def low() -> Int = 1\n", "other.agc": wide("g", 300), "o_test.agc": 'import O from "other"\n\n'
        'def test_a() -> Result[Void] = Test.assert(O.g1(1, "a") == "a2", "no")\n',
        **{"u%d.agc" % i: 'import Low from "low"\n\ndef low() -> Int = Low.low()\n\n' + wide("f", 100)
           for i in range(3)}})
    names = ["low.agc", "other.agc", "o_test.agc", "u0.agc", "u1.agc", "u2.agc"]
    first, second = (steps(tmp_path, "b", False, *names) for _ in range(2))
    start = steps(tmp_path, "b", False, "low.agc")
    assert (second - start) * 20 < first - start, (start, first, second)
    assert (steps(tmp_path, "b", False, "u0.agc") - start) * 20 < first - start
    edit(tmp_path / "low.agc", "= 1", "= 2")
    assert steps(tmp_path, "b", False, *names) - start < (first - start) * 0.75
    assert steps(tmp_path, "b", False, *names) == second


def test_a_buffer_leaves_the_entry_of_its_file(tmp_path):
    """`check --stdin` of another text for a file is no change of the file."""
    lay_out(tmp_path, {"base.agc": "def one() -> Int = 1\n", "a.agc": 'import B from "base"\n\n' + wide("f", 300)
                       + "\ndef a() -> Int = B.one()\n", "b.agc": 'import A from "a"\n\ndef b() -> Int = A.a()\n'})
    first, second = (steps(tmp_path, "b", False, "a.agc", "b.agc", "base.agc") for _ in range(2))
    text = (tmp_path / "a.agc").read_text(encoding="utf-8") + "\n# another text\n"
    done = run(cli() + ["check", "--stdin", "a.agc"], cwd=tmp_path, stdin=text,
               env=vm_environment({"AGENTICA_BUILD_DIR": str(tmp_path / "b")}))
    assert done.code == 0
    assert steps(tmp_path, "b", False, "a.agc", "b.agc", "base.agc") == second < first / 5


def test_a_library_that_cannot_be_built_stops_only_the_files_that_may_use_it(tmp_path):
    module_folder(tmp_path)
    (tmp_path / "native" / "adder.c").unlink()
    lay_out(tmp_path, {"base.agc": wide("f", 300), "a.agc": 'import B from "base"\n\ndef a() -> String = B.f1(1, "a")\n'})
    first, second = (steps(tmp_path, "b", False, "a.agc", "base.agc") for _ in range(2))
    assert second < first / 5
    assert refused(tmp_path, ["a.agc", "base.agc", "adder.agc"])[1] == 1
