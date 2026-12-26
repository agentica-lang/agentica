"""Programs of several files, run with the product CLI.

Each case writes a few modules into a temporary folder and runs the root program with `--json`, or runs a CLI command
that shows how imports resolve. The diagnostics of the linker and the checker for such programs are tested through
`check` in the tests/test_spec_*.py modules and the frozen goldens. The cases run on dist/agentica, or on the
executable that AGENTICA_TEST_EXECUTABLE names.
"""
import itertools
import json
import os
import shutil
from pathlib import Path

import pytest

from tests.agentica_test import ROOT, WINDOWS, cli, report_cases, run, vm_environment

EXAMPLE = ROOT / "examples" / "json-modules.agc"


@pytest.fixture
def workspace(tmp_path):
    """The writer of a fresh folder of modules (name -> text) for each call; the original gave each call its own dir."""
    count = itertools.count()

    def write(files):
        directory = (tmp_path / ("modules-%d" % next(count))).resolve()
        for name, text in files.items():
            path = directory / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(text, encoding="utf-8")
        return directory

    return write


@pytest.fixture
def scratch(tmp_path):
    """A folder to run in that holds none of the program's files."""
    directory = (tmp_path / "cwd").resolve()
    directory.mkdir()
    return directory


def agentica(scratch, *arguments, env=None, cwd=None):
    return run(cli() + [str(argument) for argument in arguments], env=vm_environment(env), cwd=cwd or scratch)


def run_root(scratch, directory, name="root.agc", max_steps=None, env=None):
    """Run a program; returns (stdout, the JSON diagnostic of a failed run or None, stderr)."""
    arguments = ["--json"] + (["--max-steps", str(max_steps)] if max_steps else []) + [directory / name]
    result = agentica(scratch, *arguments, env=env)
    if result.code == 0:
        return result.stdout, None, result.stderr
    return result.stdout, json.loads(result.stderr.strip().split("\n")[-1]), result.stderr


def output_of(workspace, scratch, files, name="root.agc", env=None):
    """The stdout of a program that runs to its end."""
    out, problem, errors = run_root(scratch, workspace(files), name, env=env)
    assert problem is None, errors
    return out


def test_methods_work_on_values_whose_types_come_from_another_file(workspace, scratch):
    assert output_of(workspace, scratch, {
        "lib.agc": ("struct Box\n  label: String\nend\n\n"
                    "def make(text: String) -> Box\n  return Box(label: text)\nend\n\n"),
        "root.agc": "import Lib from \"lib\"\ndef main() -> Void\n  b = Lib.make(\" hi \")\n  IO.inspect(b.label.strip.upcase.size)\nend\n\n"}) == "2\n"


def test_blocks_in_an_imported_file_call_that_files_private_helpers_and_types(workspace, scratch):
    assert output_of(workspace, scratch, {
        "lib.agc": ("def doubled(xs: List[Int]) -> List[Int]\n  pairs = xs.map do |x| Pair(n: twice(x)) end\n  return pairs.map do |p: Pair| p.n end\nend\n\n"
                    "private\n\n"
                    "struct Pair\n  n: Int\nend\n\n"
                    "def twice(n: Int) -> Int\n  return n * 2\nend\n\n"),
        "root.agc": "import Lib from \"lib\"\ndef main() -> Void\n  IO.inspect(Lib.doubled([1, 2]))\nend\n\n"}) == "[2, 4]\n"


def test_interpolation_in_an_imported_function_reaches_that_files_private_helpers(workspace, scratch):
    assert output_of(workspace, scratch, {
        "lib.agc": ('def label(n: Int) -> String\n  return "n=#{twice(n)}"\nend\n\n'
                    "private\n\n"
                    "def twice(n: Int) -> Int\n  return n * 2\nend\n\n"),
        "root.agc": "import Lib from \"lib\"\ndef main() -> Void\n  puts(Lib.label(3))\nend\n\n"}) == "n=6\n"


def test_the_embedded_string_queue_preserves_fifo_and_old_values_without_local_std_files(workspace, scratch):
    directory = workspace({
        "std/queue.agc": "this local file must not be loaded\n",
        "root.agc": "import Queue from \"std/queue\"\nimport Again from \"std/queue\"\ndef main() -> Void\n  original: Queue.Queue[String] = Queue.new()\n  q: Again.Queue[String] = Queue.push(original, \"\")\n  q = Queue.push(q, \"same\")\n  q = Queue.push(q, \"same\")\n  IO.inspect(Queue.size(q))\n  IO.inspect(Queue.empty?(original))\n  IO.inspect(not Result.ok?(Queue.pop(original)))\n  IO.inspect(not Result.ok?(Queue.peek(original)))\n  IO.inspect(Result.unwrap!(Queue.peek(q)))\n  while not Queue.empty?(q)\n    item = Result.unwrap!(Queue.pop(q))\n    puts(item.value)\n    q = item.remaining\n  end\n  IO.inspect(Queue.size(q))\nend\n\n"})
    expected = "3\ntrue\ntrue\ntrue\n\"\"\n\nsame\nsame\n0\n"
    assert run_root(scratch, directory)[0] == expected
    # Without --json, as a user runs it, from a folder that has no std/ either.
    plain = agentica(scratch, directory / "root.agc")
    assert (plain.code, plain.stdout, plain.stderr) == (0, expected, "")


# The AGENTICA_PATH separator and the folder separator of the system under test (a Windows build run under Wine too).
PATH_SEPARATOR = ";" if WINDOWS else ":"
SEPARATOR = "\\" if WINDOWS else "/"
# A name no real machine has under a system root (/usr/share/agentica/lib on Linux), so a search that runs out of roots
# ends in CHECK-IMPORT-IO whatever the host has installed.
PROBE = "pkgroots_probe"
LIBRARY_ROOT = "import Value from \"pkg/%s/value\"\ndef main() -> Void\n  puts(Value.read())\nend\n\n" % PROBE


def library(name):
    return 'def read() -> String\n  return "%s"\nend\n\n' % name


def test_pkg_roots_search_project_environment_then_user_data_independent_of_cwd(workspace, scratch):
    directory = workspace({
        "root.agc": LIBRARY_ROOT,
        "agc_libs/%s/value.agc" % PROBE: library("project"),
        "first/%s/value.agc" % PROBE:
            'import Helper from "helper"\ndef read() -> String\n  return Helper.read()\nend\n\n',
        "first/%s/helper.agc" % PROBE: library("first"),
        "second/%s/value.agc" % PROBE: library("second"),
        "third/%s/value.agc" % PROBE: library("third"),
        "xdg/agentica/lib/%s/value.agc" % PROBE: library("xdg"),
        "data/agentica/lib/%s/value.agc" % PROBE: library("local"),
        "home/.local/share/agentica/lib/%s/value.agc" % PROBE: library("home")})
    # The same roots, spelled as each system allows: a trailing separator, forward slashes (a drive path on Windows),
    # and both kinds of separator in one entry, with empty entries between and around them.
    first = str(directory / "first") + SEPARATOR
    second = str(directory / "second").replace("\\", "/")
    third = str(directory).replace("\\", "/") + SEPARATOR + "third"
    env = {"AGENTICA_PATH": PATH_SEPARATOR.join(["", str(directory / "absent"), first, "", second, third, ""]),
           "XDG_DATA_HOME": str(directory / "xdg"), "LOCALAPPDATA": str(directory / "data"),
           "HOME": str(directory / "home")}
    # The user root is %LOCALAPPDATA% on Windows and XDG_DATA_HOME elsewhere; each ignores the other variable. HOME is
    # read only when XDG_DATA_HOME is not absolute, so its library is never found here ("home" is never printed).
    user = "local" if WINDOWS else "xdg"
    for expected, removed in [("project", "agc_libs"), ("first", "first"), ("second", "second"), ("third", "third"),
                              (user, "data" if WINDOWS else "xdg"), (None, None)]:
        out, problem, errors = run_root(scratch, directory, env=env)
        if expected is None:
            assert problem["code"] == "CHECK-IMPORT-IO", errors
            break
        assert problem is None, errors
        assert out == expected + "\n"
        shutil.rmtree(directory / removed)


def test_the_user_pkg_root_needs_an_absolute_local_app_data_on_windows_and_ignores_it_elsewhere(workspace, scratch):
    directory = workspace({"root.agc": LIBRARY_ROOT, "xdg/agentica/lib/%s/value.agc" % PROBE: library("xdg"),
                           "home/.local/share/agentica/lib/%s/value.agc" % PROBE: library("home")})
    # A relative value would depend on the working directory, so it gives no root; the folder it names exists there.
    (scratch / "relative" / "agentica" / "lib" / PROBE).mkdir(parents=True)
    (scratch / "relative" / "agentica" / "lib" / PROBE / "value.agc").write_text(library("relative"), encoding="utf-8")
    for local_app_data in ["relative", None]:
        env = {"AGENTICA_PATH": "", "XDG_DATA_HOME": str(directory / "xdg"), "HOME": str(directory / "home"),
               "LOCALAPPDATA": local_app_data}
        out, problem, errors = run_root(scratch, directory, env=env)
        if WINDOWS:
            assert problem["code"] == "CHECK-IMPORT-IO", (local_app_data, errors)
        else:
            assert (out, problem) == ("xdg\n", None), (local_app_data, errors)


def test_pkg_roots_take_only_the_absolute_forms_of_the_system(workspace, scratch):
    directory = workspace({"root.agc": LIBRARY_ROOT, "first/%s/value.agc" % PROBE: library("first")})
    # The first root has the module, so a form that is accepted is never looked into: an unreachable share is fine.
    # "\\libs" is from the root of the current drive on Windows and a plain file name elsewhere.
    forms = [("C:\\libs", WINDOWS), ("C:/libs", WINDOWS), ("\\\\server\\share\\libs", WINDOWS),
             ("\\\\server\\share", WINDOWS), ("\\libs", WINDOWS), ("//server/share/libs", True), ("/libs", True),
             ("C:libs", False), ("libs", False), ("./libs", False)]
    for form, absolute in forms:
        env = {"AGENTICA_PATH": PATH_SEPARATOR.join([str(directory / "first"), form])}
        out, problem, errors = run_root(scratch, directory, env=env)
        if absolute:
            assert (out, problem) == ("first\n", None), (form, errors)
        else:
            assert problem["code"] == "CHECK-IMPORT-PATH", (form, errors)


def test_pkg_roots_split_the_path_variable_at_the_separator_of_the_system_only(workspace, scratch):
    directory = workspace({"root.agc": LIBRARY_ROOT, "second/%s/value.agc" % PROBE: library("second")})
    foreign = ":" if WINDOWS else ";"
    # The other system's separator is part of the one entry, which names no folder, so nothing is found.
    env = {"AGENTICA_PATH": foreign.join([str(directory / "absent"), str(directory / "second")])}
    out, problem, errors = run_root(scratch, directory, env=env)
    assert problem["code"] == "CHECK-IMPORT-IO", errors
    env = {"AGENTICA_PATH": PATH_SEPARATOR.join([str(directory / "absent"), str(directory / "second")])}
    out, problem, errors = run_root(scratch, directory, env=env)
    assert (out, problem) == ("second\n", None), errors


def test_imports_share_canonical_identities_and_resolve_relative_to_each_file(workspace, scratch):
    assert output_of(workspace, scratch, {
        "library/models.agc": ("struct Value\n  n: Int\nend\n\n"
                               "def read(value: Value) -> Int\n  return value.n\nend\n\n"
                               "private\n\n"
                               'def main() -> Void\n  puts("must not run")\nend\n\n'),
        "library/outer.agc": ('import Models from "models"\n'
                              "def make(n: Int) -> Models.Value\n"
                              "  return Models.Value(n: n)\n"
                              "end\n"
                              "\n"),
        "root.agc": "import First from \"library/models\"\nimport Second from \"library/../library/models\"\nimport Outer from \"library/outer\"\ndef main() -> Void\n  value: Second.Value = Outer.make(42)\n  IO.inspect(First.read(value))\n  IO.inspect(Second.read(First.Value(n: 7)))\nend\n\n"}) == "42\n7\n"


def test_private_helpers_and_same_names_in_different_modules_stay_separate(workspace, scratch):
    assert output_of(workspace, scratch, {
        "a.agc": ("def apply(n: Int) -> Int\n  return helper(n)\nend\n\n"
                  "private\n\n"
                  "def helper(n: Int) -> Int\n  return n + 1\nend\n\n"),
        "b.agc": ("def apply(n: Int) -> Int\n  return helper(n)\nend\n\n"
                  "private\n\n"
                  "def helper(n: Int) -> Int\n  return n + 10\nend\n\n"),
        "root.agc": "import A from \"a\"\nimport B from \"b\"\ndef main() -> Void\n  IO.inspect(List.map([1, 2], &A.apply))\n  IO.inspect(List.map([1, 2], &B.apply))\nend\n\n"}) == "[2, 3]\n[11, 12]\n"


def test_imported_structs_and_enums_print_their_declared_names(workspace, scratch):
    directory = workspace({
        "a.agc": ("struct Point\n  x: Int\nend\n\n"
                  "enum Shape\n  Dot(Point)\n  Empty\nend\n\n"
                  'def show() -> Void\n  puts("#{Point(x: 2)} #{Shape.Empty}")\nend\n\n'),
        "b.agc": "struct Point\n  y: Int\nend\n\n",
        "root.agc": "import A from \"a\"\nimport B from \"b\"\n\nstruct Both\n  a: A.Point\n  b: B.Point\nend\n\ndef main() -> Void\n  A.show()\n  p = A.Point(x: 3)\n  puts(p)\n  puts(B.Point(y: 4).inspect)\n  puts([A.Shape.Dot(p)].to_s)\n  puts({\"k\": ok(A.Shape.Empty)})\n  IO.warn(p)\n  IO.warn(JSON.schema(Both))\nend\n\n"})
    out, problem, errors = run_root(scratch, directory)
    assert problem is None, errors
    assert out == "Point(x: 2) Shape.Empty\nPoint(x: 3)\nPoint(y: 4)\n[Shape.Dot(Point(x: 3))]\n{\"k\": ok(Shape.Empty)}\n"
    warnings = errors.strip().split("\n")
    assert warnings[0] == "Point(x: 3)"
    assert len(json.loads(warnings[1])["$defs"]) == 2


def test_the_schema_of_a_codec_from_another_module_is_the_one_of_its_type(workspace, scratch):
    types = "struct Leaf\n  %s: Int\nend\n\nstruct Tree\n  leaf: Leaf\nend\n\ndef codec() -> Codec[Tree] = Tree.codec\n\n"
    assert output_of(workspace, scratch, {
        "a.agc": types % "x",
        "b.agc": types % "y",
        "root.agc": ("import A from \"a\"\nimport B from \"b\"\n\n"
                     "def schema_of[T](codec: Codec[T]) -> JSON.Value = codec.schema\n\n"
                     "def main() -> Void\n"
                     "  puts(schema_of(A.codec()) == JSON.schema(A.Tree))\n"
                     "  puts(schema_of(B.Tree.codec) == JSON.schema(B.Tree))\n"
                     "  puts(A.codec().schema == B.codec().schema)\nend\n\n")}) == "true\ntrue\nfalse\n"


SCHEMA_TYPES = (
    "enum Mode\n  On\n  Off\nend\n\nstruct Leaf\n  mode: Mode\nend\n\n"
    "struct Box[T]\n  value: T\n  next: Optional[Box[T]]\nend\n\n"
    "struct Tree\n  box: Box[Leaf]\n  kids: List[Tree]\nend\n\n")


def test_a_schema_names_its_types_the_same_in_the_root_and_in_an_imported_file(workspace, scratch):
    show = "def main() -> Void\n  puts(JSON.schema(%s))\nend\n\n"
    other = "struct Leaf\n  other: Int\nend\n\n"
    roots = {
        "itself": {"root.agc": SCHEMA_TYPES + show % "Tree"},
        "imported": {"types.agc": SCHEMA_TYPES,
                     "root.agc": 'import Types from "types"\n\n' + show % "Types.Tree"},
        "after another import": {
            "types.agc": SCHEMA_TYPES, "other.agc": other,
            "root.agc": ('import Other from "other"\nimport Types from "types"\n\nstruct Leaf\n  o: Other.Leaf\nend\n\n'
                         "def unrelated(leaf: Leaf) -> Int = leaf.o.other\n\n" + show % "Types.Tree")},
        "a module block": {"root.agc": "module Types\n" + SCHEMA_TYPES + "end\n\n" + show % "Types.Tree"},
    }
    found = {name: output_of(workspace, scratch, files) for name, files in roots.items()}
    assert set(found.values()) == {found["itself"]}, found
    schema = json.loads(found["itself"])
    assert list(schema["$defs"]) == ["Box[Leaf]", "Tree", "Leaf", "Mode"]
    assert schema["properties"]["box"] == {"$ref": "#/$defs/Box%5BLeaf%5D"}


def test_a_schema_numbers_the_types_of_one_name_in_the_order_it_reaches_them(workspace, scratch):
    imports = ['import A from "a"\n', 'import B from "b"\n']
    body = ("struct Both\n  b: B.Leaf\n  a: A.Leaf\n  box: A.Box[A.Leaf]\n  other: B.Box[B.Leaf]\n"
            "  mixed: A.Box[B.Leaf]\nend\n\ndef main() -> Void\n  puts(JSON.schema(Both))\nend\n\n")
    types = "struct Leaf\n  %s: Int\nend\n\nstruct Box[T]\n  %s: T\nend\n\n"
    documents = [
        output_of(workspace, scratch, {"a.agc": types % ("x", "x"), "b.agc": types % ("y", "y"),
                                       "root.agc": "".join(order) + "\n" + body})
        for order in (imports, imports[::-1])]
    assert documents[0] == documents[1]
    schema = json.loads(documents[0])
    fields = {name: list(entry["properties"]) for name, entry in schema["$defs"].items()}
    assert fields == {"Leaf": ["y"], "Leaf-2": ["x"], "Box[Leaf-2]": ["x"], "Box-2[Leaf]": ["y"], "Box[Leaf]": ["x"]}
    assert [entry["$ref"] for entry in schema["properties"].values()] == [
        "#/$defs/Leaf", "#/$defs/Leaf-2", "#/$defs/Box%5BLeaf-2%5D", "#/$defs/Box-2%5BLeaf%5D",
        "#/$defs/Box%5BLeaf%5D"]


def test_import_paths_name_modules_without_an_extension(workspace, scratch):
    assert output_of(workspace, scratch, {
        "lib/util.agc": 'def read() -> String\n  return "util"\nend\n\n',
        "app/root.agc": "import Util from \"../lib/util\"\ndef main() -> Void\n  puts(Util.read())\nend\n\n"}, "app/root.agc") == "util\n"


def test_nullary_variants_need_no_parentheses_locally_and_through_an_alias(workspace, scratch):
    assert output_of(workspace, scratch, {
        "shapes.agc": "enum Shape\n  Dot\n  Box(Int)\nend\n\n",
        "root.agc": "import S from \"shapes\"\n\nenum Command\n  Show\n  Add(Int)\nend\n\ndef main() -> Void\n  c = Command.Show\n  case c\n    Command.Show -> puts(\"show\")\n    Command.Add(n) -> puts(n.to_s)\n  end\n  s = S.Shape.Dot\n  case s\n    S.Shape.Dot -> puts(\"dot\")\n    _ -> puts(\"other\")\n  end\nend\n\n"}) == "show\ndot\n"


def test_a_struct_update_follows_the_rules_of_construction_across_files(workspace, scratch):
    # An exported struct can be updated by an importer; a module may update its own private structs.
    assert output_of(workspace, scratch, {
        "lib.agc": ("struct Box\n  label: String\n  size: Int\nend\n\n"
                    'def make() -> Box\n  return Box(label: "a", size: 1)\nend\n\n'
                    "def grow(b: Box) -> Box\n  return b.with(size: b.size + 1)\nend\n\n"
                    "def hidden() -> Hidden\n  return Hidden(n: 1).with(n: 2)\nend\n\n"
                    "private\n\n"
                    "struct Hidden\n  n: Int\nend\n\n"),
        "root.agc": "import Lib from \"lib\"\n\ndef main() -> Void\n  b = Lib.make().with(label: \"b\")\n  puts(Lib.grow(b))\n  puts(Lib.hidden().n)\nend\n\n"}) == "Box(label: \"b\", size: 2)\n2\n"
    # A builtin record that std/http re-exports is updated like a struct of the module.
    assert output_of(workspace, scratch, {
        "root.agc": "import HTTP from \"std/http\"\n\ndef main() -> Void\n  o = HTTP.ClientOptions()\n  p = o.with(timeout_ms: 5000, tls: none)\n  puts(p.timeout_ms)\n  puts(o.timeout_ms)\nend\n\n"}) == "5000\n30000\n"
    # Alias.with(...) is a call of the module's function named with, not an update.
    assert output_of(workspace, scratch, {
        "lib.agc": "def with(n: Int) -> Int\n  return n + 1\nend\n\n",
        "root.agc": "import Lib from \"lib\"\n\ndef main() -> Void\n  puts(Lib.with(1))\nend\n\n"}) == "2\n"


def test_a_runtime_failure_in_a_dependency_keeps_the_original_file_span(workspace, scratch):
    directory = workspace({
        "root.agc": "import A from \"a\"\ndef main() -> Void\n  IO.inspect(A.fail(0))\nend\n\n",
        "a.agc": "def fail(n: Int) -> Int\n  return 1 / n\nend\n\n"})
    _out, problem, errors = run_root(scratch, directory)
    assert problem is not None, errors
    assert problem["code"] == "RUNTIME-DIVISION-BY-ZERO"
    assert problem["range"]["start"]["line"] == 2
    assert Path(problem["file"]) == directory / "a.agc"


def test_imported_task_callbacks_keep_the_execution_budget(workspace, scratch):
    directory = workspace({
        "root.agc": "import Worker from \"worker\"\ndef main() -> Void\n  task = Task.spawn(&Worker.run, 0)\n  IO.inspect(Task.await(task))\nend\n\n",
        "worker.agc": "def run(n: Int) -> Int\n  while n < 100\n    n = n + 1\n  end\n  return n\nend\n\n"})
    out, problem, errors = run_root(scratch, directory)
    assert problem is None, errors
    assert out == "100\n"
    _out, limited, _errors = run_root(scratch, directory, max_steps=30)
    assert limited["code"] == "RUNTIME-STEP-LIMIT"


def test_a_bdd_step_program_imports_its_handlers_which_share_std_bdd(workspace, scratch):
    directory = workspace({
        "steps.agc": "import BDD from \"std/bdd\"\nimport Assertions from \"assertions\"\n\ndef main() -> Void\n  BDD.run([BDD.step(\"it works\", &Assertions.verify)])\nend\n\n",
        "assertions.agc": ('import Spec from "std/bdd"\nimport Queue from "std/queue"\n\n'
                           'def verify(ctx: Spec.Context, args: List[String]) -> Spec.Context\n  q = Queue.from(["imported handler"])\n  return Spec.assert(ctx, Result.unwrap!(Queue.peek(q)) == "imported handler", "imported handler")\nend\n\n'),
        "test.feature": "Feature: Modules\nScenario: Imported handler\nThen it works\n"})
    result = agentica(scratch, "test", "--json", directory / "test.feature", "--steps", directory / "steps.agc")
    assert result.code == 0, result.stderr
    report = json.loads(result.stdout)
    assert report["ok"] is True
    assert len(report_cases(report)) == 1


def test_the_combined_json_module_example_runs_through_the_cli(scratch):
    result = agentica(scratch, EXAMPLE)
    assert result.code == 0
    assert result.stderr == ""
    lines = result.stdout.split("\n")
    assert json.loads(lines[0]) == {"result": 42}
    assert lines[1] == "[2, 4]"
    assert json.loads(lines[2])["required"] == ["left", "right"]


def test_imported_generic_enums_resolve_constructors_and_exhaustive_patterns(workspace, scratch):
    assert output_of(workspace, scratch, {
        "option.agc": "enum Option[T]\n  Some(T)\n  None\nend\n\n",
        "root.agc": "import Domain from \"option\"\ndef main() -> Void\n  value: Domain.Option[Int] = Domain.Option.Some(7)\n  case value do\n    Domain.Option.Some(item) ->\n      puts(item.to_s)\n    Domain.Option.None ->\n      puts(\"empty\")\n  end\n  empty: Domain.Option[String] = Domain.Option.None()\n  case empty do\n    Domain.Option.Some(item) ->\n      puts(item)\n    Domain.Option.None ->\n      puts(\"none\")\n  end\nend\n\n"}) == "7\nnone\n"


def test_help_does_not_know_the_internal_http_wire_builtins(scratch):
    for arguments in [["help", "HttpWire.accept"], ["help", "HttpWire.chunk", "--json"], ["help", "HttpWire.servic"]]:
        result = agentica(scratch, *arguments)
        assert result.code == 2, str(arguments)
        assert result.stderr == "agentica: unknown builtin %s\n" % arguments[1]
