"""A package that keeps its modules in `src/` (docs/grammar/05b-modules.md, issue 2024).

The packages are written to deps/ by hand (no fetching), as in tests/test_spec_packages.py. With a `src/` folder,
`pkg/NAME/PATH` is `src/PATH.agc` of the package and only that file; a package with no `src/` keeps its layout. Cases
assert codes and the span of the import (never message text).
"""
import json
from pathlib import Path

from tests.agentica_test import cli, run, vm_environment
from tests.package_support import Workspace, dependency

HERMETIC = {"AGENTICA_PATH": "", "XDG_DATA_HOME": "/nonexistent-agentica-xdg",
            "LOCALAPPDATA": "/nonexistent-agentica-xdg"}
GIT = "https://github.com/owner/greeter.git"
SHOUT = "def shout(text: String) -> String\n  return text.upcase\nend\n"
GREET = ('import Shout from "util/shout"\n\n'
         'def hello(name: String) -> String\n  return Shout.shout("hello #{name}")\nend\n')
OTHER = 'def other() -> String\n  return "root"\nend\n'
MAIN = 'import Greet from "pkg/greeter/greet"\n\ndef main() -> Void\n  puts(Greet.hello("ana"))\nend\n'


def project(base, files, main=MAIN):
    """A project that depends on greeter, whose files are `files`."""
    ws = Workspace(base)
    ws.add_package("greeter", GIT, files, tag="v1.2.3")
    ws.write_manifest({"greeter": dependency(GIT, tag="v1.2.3")})
    ws.write_lock()
    (ws.project / "main.agc").write_text(main, encoding="utf-8")
    return ws


def environment(ws):
    return vm_environment({**HERMETIC, **ws.cache_variables})


def check(ws):
    """The problem that `--json check` reports for main.agc, or None when it checks clean."""
    result = run(cli() + ["--json", "check", str(ws.project / "main.agc")], cwd=ws.base, env=environment(ws))
    if result.code == 0:
        return None
    assert result.code == 1, result.stderr
    return json.loads(result.stderr)


def test_a_package_with_src_runs_unchanged_imports_and_stores_the_path_in_src(tmp_path):
    ws = project(tmp_path, {"src/greet.agc": GREET, "src/util/shout.agc": SHOUT})
    ran = run(cli() + [str(ws.project / "main.agc")], cwd=ws.base, env=environment(ws))
    assert (ran.code, ran.stdout) == (0, "HELLO ANA\n"), ran.stderr
    output = tmp_path / "out.agcb"
    built = run(cli() + ["compile", str(ws.project / "main.agc"), "-o", str(output)], cwd=ws.base, env=environment(ws))
    assert built.code == 0, built.stderr
    for name in [b"pkg/greeter@v1.2.3/src/greet.agc", b"pkg/greeter@v1.2.3/src/util/shout.agc"]:
        assert name in output.read_bytes()


def test_a_relative_import_stays_relative_to_its_file_inside_src(tmp_path):
    loud = 'import Shout from "shout"\n\ndef loud() -> String\n  return Shout.shout("loud")\nend\n'
    main = 'import Loud from "pkg/greeter/util/loud"\n\ndef main() -> Void\n  puts(Loud.loud())\nend\n'
    ws = project(tmp_path, {"src/greet.agc": GREET, "src/util/shout.agc": SHOUT, "src/util/loud.agc": loud}, main=main)
    ran = run(cli() + [str(ws.project / "main.agc")], cwd=ws.base, env=environment(ws))
    assert (ran.code, ran.stdout) == (0, "LOUD\n"), ran.stderr


def test_a_file_at_the_root_is_not_a_module_when_the_package_has_src(tmp_path):
    ws = project(tmp_path, {"src/greet.agc": GREET, "src/util/shout.agc": SHOUT, "other.agc": OTHER},
                 main='import Other from "pkg/greeter/other"\n\ndef main() -> Void\n  puts(Other.other())\nend\n')
    problem = check(ws)
    assert problem["code"] == "CHECK-IMPORT-IO"
    assert (problem["range"]["start"]["line"], problem["range"]["start"]["column"]) == (1, 1)
    assert problem.get("help")


def test_a_module_in_src_and_at_the_root_is_ambiguous(tmp_path):
    ws = project(tmp_path, {"src/greet.agc": GREET, "src/util/shout.agc": SHOUT, "greet.agc": GREET})
    problem = check(ws)
    assert problem["code"] == "CHECK-IMPORT-PATH"
    assert (problem["range"]["start"]["line"], problem["range"]["start"]["column"]) == (1, 1)
    assert Path(problem["file"]) == ws.project / "main.agc"


def test_a_package_without_src_keeps_its_layout(tmp_path):
    ws = project(tmp_path, {"greet.agc": GREET, "util/shout.agc": SHOUT})
    ran = run(cli() + [str(ws.project / "main.agc")], cwd=ws.base, env=environment(ws))
    assert (ran.code, ran.stdout) == (0, "HELLO ANA\n"), ran.stderr


def test_a_missing_module_of_a_package_without_src_has_no_src_help(tmp_path):
    ws = project(tmp_path, {"greet.agc": GREET, "util/shout.agc": SHOUT},
                 main='import Other from "pkg/greeter/other"\n\ndef main() -> Void\n  puts(Other.other())\nend\n')
    problem = check(ws)
    assert problem["code"] == "CHECK-IMPORT-IO"
    assert not problem.get("help")


def test_a_dot_dot_in_a_package_import_is_an_import_path_error(tmp_path):
    ws = project(tmp_path, {"src/greet.agc": GREET, "src/util/shout.agc": SHOUT, "other.agc": OTHER},
                 main='import Other from "pkg/greeter/../other"\n\ndef main() -> Void\n  puts(Other.other())\nend\n')
    problem = check(ws)
    assert problem["code"] == "CHECK-IMPORT-PATH"
    assert (problem["range"]["start"]["line"], problem["range"]["start"]["column"]) == (1, 1)


def test_a_relative_import_inside_src_may_reach_the_package_root(tmp_path):
    greet = 'import Other from "../other"\n\ndef hello(name: String) -> String\n  return Other.other() + name\nend\n'
    ws = project(tmp_path, {"src/greet.agc": greet, "other.agc": OTHER})
    ran = run(cli() + [str(ws.project / "main.agc")], cwd=ws.base, env=environment(ws))
    assert (ran.code, ran.stdout) == (0, "rootana\n"), ran.stderr


def test_a_test_in_test_imports_the_modules_of_src_by_a_relative_path(tmp_path):
    folder = tmp_path / "package"
    files = {"agentica.toml": 'name = "greeter"\n', "src/greet.agc": GREET.replace('"util/shout"', '"shout"'),
             "src/shout.agc": SHOUT,
             "test/greet_test.agc": ('import Greet from "../src/greet"\n\ndef test_hello() -> Result[Void]\n'
                                     '  return Test.eq(Greet.hello("ana"), "HELLO ANA")\nend\n')}
    for path, text in files.items():
        (folder / path).parent.mkdir(parents=True, exist_ok=True)
        (folder / path).write_text(text, encoding="utf-8")
    tested = run(cli() + ["--json", "test"], cwd=folder, env=vm_environment(HERMETIC))
    report = json.loads(tested.stdout)
    assert (tested.code, report["passed"], report["failed"]) == (0, 1, 0), tested.stdout + tested.stderr
