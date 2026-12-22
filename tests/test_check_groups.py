"""`agentica check` over several files checks them together (issue #2348, compiler/analysis/check_group.agc).

A run must answer, byte for byte, what one run for each file answers, which checks the file alone. The driver in
tests/fixtures/check-groups/ says which files passed as a group, so a group that holds nothing fails here.
"""
import json
import re

import pytest

from tests.agentica_test import (
    POSIX_PYTHON, ROOT, SKIP_BUILD, cli, host_only, run, skip, vm_environment,
)
from tests.package_support import Workspace, dependency
from tests.test_check_cache import wide_template
from tests.test_cli_check import STYLES, compare_with_single_runs, lay_out, project
from tests.test_spec_package_native_build import path_dependency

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
        report = compare_with_single_runs(names, together, alone)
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
    compare_with_single_runs(names, together, alone)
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
        path = tmp_path / "one" / name
        text = path.read_text(encoding="utf-8")
        assert old in text, at
        path.write_text(text.replace(old, new), encoding="utf-8")
        alone = {("json", each): ask(tmp_path, "fresh-%d" % at, "--json", "check", each) for each in names}
        report = compare_with_single_runs(names, {"json": ask(tmp_path, "kept", "--json", "check", *names)}, alone)
        passed.append(sum(entry["ok"] for entry in report["files"]))
    assert min(passed) < max(passed) and passed[-1] == max(passed), passed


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
    report = compare_with_single_runs(names, {"json": ask(tmp_path, "b", "--json", "check", *names)}, alone)
    assert [entry["ok"] for entry in report["files"]] == [False, False, True, True]


def wide(name, count):
    """A module of `count` functions that import nothing."""
    return "\n".join("def %s%d(n: Int, text: String) -> String\n  m = n + %d\n  text + m.to_s\nend\n" % (name, i, i)
                     for i in range(count))


@pytest.mark.parametrize("broken", [False, True])
def test_a_module_that_many_files_import_is_checked_once(tmp_path, broken):
    """Counted in VM steps, which are the same on every run: a broken module that all import costs each importer little
    more than a warm check, not the parse and the check of everything it imports."""
    if "trace off" in run(cli() + ["--version"], env=vm_environment(), cwd=tmp_path).stdout:
        skip(SKIP_BUILD, "the CLI was built with TRACE=0")
    bad = 'def bad() -> Int = %s\n' % ('"a"' if broken else "1")
    lay_out(tmp_path, {
        "low.agc": bad, "big.agc": 'import Low from "low"\n\ndef low() -> Int = Low.bad()\n\n' + wide("f", 600),
        **{"u%d.agc" % i: 'import B from "big"\n\ndef u() -> String = B.f%d(1, "a")\n' % i for i in range(8)}})

    def steps(*names):
        trace = tmp_path / "trace"
        done = ask(tmp_path, "build-%d" % len(names), "check", *names,
                   AGENTICA_VM_TRACE="profile", AGENTICA_VM_TRACE_FILE=str(trace))
        assert done.code == int(broken)
        found = re.search(r"profile total .*?steps=(\d+)", trace.read_text(encoding="utf-8"))
        trace.unlink()
        return int(found.group(1))

    one, many = steps("u0.agc"), steps(*("u%d.agc" % i for i in range(8)))
    assert many < (4 if broken else 2) * one, (one, many)
