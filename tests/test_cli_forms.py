"""The command line of dist/agentica: the options and their mistakes, the three forms of a diagnostic, program runs,
compile and help, against a golden of the whole output.

This is a CLI output golden, like the VM goldens of tests/fixtures/vm/: it compares exit code, stdout and stderr byte
for byte, message and help texts included. AGENTS.md's "never message text" applies to hand-written assertions, not to
a golden that `make goldens` rewrites (so a change of wording is one command and a reviewed diff).

The cases ran through both command lines (the original front end, the development oracle, and the binary) until
that front end went; they agreed on every byte of the exit code, stdout and stderr. tests/fixtures/cli/forms.json
keeps that output. A change of the command line on purpose rewrites it with `make goldens` (or
`poetry run python -m tests.test_cli_forms freeze`), and the diff of the file is the review. The temp folder and the version are written as <work> and <version>.
A file that `compile` writes is only noted as written or not (its bytes carry the version)."""
import json
import re
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path, PureWindowsPath

import pytest

from tests.agentica_test import FIXTURES, agentica_version, binary, run, vm_environment
from tests.vm_diff_support import relocate_windows

FROZEN = FIXTURES / "cli" / "forms.json"
JOBS = 6

FILES = {
    "ok.agc": 'def main() -> Void\n  puts("ok")\nend\n',
    "args.agc": (
        'def main() -> Void\n  puts(System.args().join("|"))\n  IO.warn("to stderr")\n  name = IO.gets()\n'
        '  if name.ok?\n    puts("hello #{name.unwrap!}")\n  end\n  print("rest=#{IO.read()}")\n'
        '  System.exit(3)\nend\n'),
    "loop.agc": "def main() -> Void\n  while true\n  end\nend\n",
    "divide.agc": "def main() -> Void\n  puts(1 / 0)\nend\n",
    "lex.agc": 'def main() -> Void\n  puts("unterminated)\nend\n',
    "parse.agc": 'def main() -> Void\n  puts "hello"\nend\n',
    "tab.agc": 'def main() -> Void\n\tx: Int = "a"\n\tputs(x)\nend\n',
    "crlf.agc": 'def main() -> Void\r\n  x: Int = "a"\r\n  puts(x)\r\nend\r\n',
    "unicode.agc": 'def main() -> Void\n  puts("héllo")\n  x: Int = "éé"\nend\n',
    "pkg/agentica.toml": 'name = "app"\n',
    "multiline.agc": 'def main() -> Void\n  x = [1, 2,\n    3] - "s"\nend\n',
    "labels.agc": (
        "def add(a: Int, b: Int) -> Int\n  return a + b\nend\n\ndef main() -> Void\n  x = add(1, \"two\")\n"
        "  puts(x)\nend\n"),
    "twice.agc": "def main() -> Void\n  puts(\"x\")\nend\n\ndef main() -> Void\nend\n",
    "helped.agc": "def main() -> Void\n  values = []\nend\n",
    "lazy_concat.agc": "def main() -> Void\n  steps = [1].lazy.concat([2])\nend\n",
    "missing_import.agc": 'import Nothing from "nothing"\n\ndef main() -> Void\n  puts("x")\nend\n',
    "std_error.agc": 'import Queue from "std/queue"\n\ndef main() -> Void\n  puts(Queue.nope())\nend\n',
    "lib/util.agc": (
        'def boom(n: Int) -> Int\n  return n / 0\nend\n\ndef bad() -> Int\n  return "s"\nend\n'),
    "sub/boom.agc": (
        'import Util from "../lib/util"\n\ndef main() -> Void\n  puts("start")\n  puts(Util.boom(1))\nend\n'),
    "sub/bad.agc": 'import Util from "../lib/util"\n\ndef main() -> Void\n  puts(Util.bad())\nend\n',
}

# Written as bytes: a file that is not UTF-8.
BINARY_FILES = {"invalid.agc": b'def main() -> Void\n  puts("a\xff\xe2\x82b")\nend\n'}

# What the stages and the runtime can say about a program, run in the three forms of a diagnostic.
PROGRAMS = ["ok.agc", "lex.agc", "parse.agc", "tab.agc", "crlf.agc", "unicode.agc", "multiline.agc", "labels.agc",
            "twice.agc", "helped.agc", "lazy_concat.agc", "missing_import.agc", "std_error.agc", "sub/bad.agc", "sub/boom.agc",
            "invalid.agc", "divide.agc", "absent.agc"]

# `help NAME` in both forms: builtins; Ruby names, synonyms and the names of other languages, which answer with the
# Ruby form; names that answer with a checker hint or with `unknown builtin`.
BUILTINS = ["String.split", "ok", "Task.await", "Map.get", "List.group_by", "String.compare",
            "String.to_int", "String.to_it", "String.trim", "String.strip", "Result.ok?", "puts", "Map.length",
            "Json.get", "strip", "trim", "push", "value!", "to_i", "ok?", "unwrap_or", "contains?", "join", "include",
            "length", "size", "contains", "reject", "float", "len", "frobnicate", "to_int", "to_float", "from_int",
            "collect", "inject", "detect", "member?", "select", "filter", "key?", "has_key?"]

# Arguments with no file: the options, their mistakes and the help.
OPTIONS = [
    ["--version"], ["-h"], ["--help"], ["-hx"], ["-xh"], ["-ab", "c"], ["--foo"], ["+x"], ["-"], ["+"], [],
    ["check"], ["compile"], ["help"], ["help", "Nope"],
    ["help", "Strin.split"], ["help", "String.to_i"], ["help", "int"], ["help", "String.chomp"],
    ["help", "String.scrub"], ["help", "a", "b", "c"], ["help", "List.map", "String.split"],
    ["--json", "help", "String.to_i"], ["--json", "help", "Zlib.crc32"],
    ["--max-steps", "10", "help", "String.to_i", "--json"], ["--ai", "help", "strip"], ["--ai", "help", "push"],
    ["--ai", "help", "Json.get"], ["--ai", "help", "Nope.frobnicate"],
    ["help", "std/nope"], ["help", "std"], ["--json", "help", "std/queue."], ["help", "HttpWire.accept"], ["help", "__fail_arg"], ["help", "Native.string_at"],
    ["help", "List.concat"], ["--json", "help", "List.concat"], ["help", "concat"], ["help", "iso8601"],
    ["help", "format_iso8601"],
    ["help", "File.Info"], ["help", "JSON.Field"], ["help", "File.Handle"], ["help", "HttpWire.Request"],
    ["--max-steps"], ["--max-steps", "x", "ok.agc"], ["--max-steps", "0", "ok.agc"], ["--max-steps", "007", "ok.agc"],
    ["--max-steps", "-1", "ok.agc"], ["--max-steps", "1.5", "ok.agc"], ["--max-steps", "#e3", "ok.agc"],
    ["--max-steps", "1", "check", "loop.agc"],
    ["--max-heap"], ["--max-heap", "0", "ok.agc"], ["--max-heap", "64MB", "ok.agc"], ["--max-heap", "256M", "ok.agc"],
    ["--max-heap", "1G", "--max-heap", "1G", "ok.agc"],
    ["--max-depth"], ["--max-depth", "0", "ok.agc"], ["--max-depth", "1000001", "ok.agc"],
    ["--max-depth", "0050000", "ok.agc"], ["--max-depth", "5", "--max-depth", "5", "ok.agc"],
    ["--max-steps=5", "ok.agc"], ["--seed", "2147483648", "ok.agc"], ["--seed", "007", "ok.agc"],
    ["--seed", "--json", "ok.agc"], ["--seed", "1", "--seed"], ["--seed", "5", "--seed", "6", "ok.agc"],
    ["--ai", "--ai", "check", "ok.agc"], ["--deny-run", "--deny-run", "ok.agc"], ["--allow-run", "ok.agc"],
    ["--sandbox", "--sandbox", "ok.agc"], ["--sandbox", "--deny-net", "--deny-fs", "--deny-env", "ok.agc"],
    ["--steps"],
    ["--flush-timeout"], ["--flush-timeout", "x", "ok.agc"], ["--flush-timeout", "10000", "ok.agc"],
    ["--schedulers"], ["--schedulers", "x", "ok.agc"], ["--schedulers", "0", "ok.agc"],
    ["--schedulers", "1025", "ok.agc"], ["--schedulers", "0001", "ok.agc"], ["--schedulers", "2", "ok.agc"],
    ["--schedulers", "1", "--schedulers", "1", "ok.agc"],
    ["--jit"], ["--jit", "fast", "ok.agc"], ["--jit", "always", "ok.agc"], ["--jit", "on", "--jit", "off", "ok.agc"],
    ["--version", "--foo"], ["--foo", "--version"], ["--", "ok.agc"], ["ok.agc", "--version"],
    ["check", "--json", "ok.agc"], ["--no-cache", "compile", "ok.agc"], ["--dump", "compile", "ok.agc", "-o", "out.agcb"],
    ["--max-steps", "1", "check", "ok.agc"], ["--json", "check", "ok.agc"], ["--ai", "check", "ok.agc"],
    ["check", "nope.agc"], ["nope.agc"], ["check", "."], ["check", "ok.agc", "divide.agc"],
    ["--json", "check", "ok.agc", "tab.agc"], ["--ai", "check", "ok.agc", "tab.agc"], ["check", "ok.agc", "nope.agc"],
    ["--max-steps", "5", "--seed", "1", "--json", "--deny-run", "--flush-timeout", "10000", "ok.agc"],
    ["--seed", "1", "--flush-timeout", "10000", "--schedulers", "1", "--deny-run", "ok.agc"],
    ["--flush-timeout", "0", "test"], ["--dump", "test"], ["--dump-ir", "test"],
    ["test", "--max-heap", "--help"],
]


class Workspace:
    """A folder with the programs of FILES, and the way to run the binary in it and write down what it did."""

    def __init__(self, work):
        self.work = Path(work).resolve()
        for name, text in FILES.items():
            path = self.work / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(text, encoding="utf-8")
        for name, data in BINARY_FILES.items():
            (self.work / name).write_bytes(data)

    def plain(self, text, escapes=True):
        # On Windows the folder is typed with backslashes in the arguments and printed with slashes by the binary, or
        # with doubled backslashes in a JSON string; each spelling becomes <work> and the rest of the path has slashes.
        if sys.platform == "win32":
            text = relocate_windows(text, PureWindowsPath(self.work), "<work>", escapes)
        else:
            text = text.replace(str(self.work), "<work>")
        return text.replace(agentica_version(), "<version>")

    def key(self, arguments, options):
        return json.dumps([[self.plain(str(argument), escapes=False) for argument in arguments], options], sort_keys=True)

    def observe(self, arguments, stdin="", cwd=None, outputs=()):
        """What the binary does for the arguments: exit code, stdout, stderr, and which of `outputs` it wrote.

        `outputs` are files the command writes (relative to cwd); they are removed before and after the run, so a
        file of an earlier case is never taken for this one's."""
        folder = self.work / cwd if cwd and not Path(cwd).is_absolute() else Path(cwd or self.work)
        for name in outputs:
            (folder / name).unlink(missing_ok=True)
        result = run([binary()] + [str(argument) for argument in arguments], stdin=stdin.encode(), cwd=folder,
                     env=vm_environment())
        written = []
        for name in outputs:
            path = folder / name
            written.append(path.exists())
            path.unlink(missing_ok=True)
        return {"code": result.code, "stdout": self.plain(result.stdout), "stderr": self.plain(result.stderr),
                "written": written}


def groups(work):
    """Every case as {group: [(arguments, options)]}; options are the keyword arguments of Workspace.observe."""
    forms = ([], ["--ai"], ["--json"])
    diagnostics = [(style + ["check", program], {}) for style in forms for program in PROGRAMS]
    # A runtime problem is the VM's; a path typed in full names the root file as typed.
    diagnostics += [(["--max-steps", "100000", program], {}) for program in ("ok.agc", "divide.agc", "sub/boom.agc")]
    diagnostics += [(["--json", "check", str(work / program)], {}) for program in ("tab.agc", "sub/bad.agc")]
    # A PKG- diagnostic of a command line: `add` with a source that is no URL and no OWNER/REPO.
    diagnostics += [(style + ["add", "jobs", "gitlab.com/owner/jobs", "--tag", "jobs-0.1.0"], {"cwd": "pkg"})
                    for style in forms]
    runs = [
        (["args.agc", "a", "b c", "--json", ""], {"stdin": "World\nline2\nline3"}),
        (["args.agc"], {}),
        (["--seed", "3", "args.agc", "x"], {"stdin": "Zed"}),
        (["--max-steps", "1000", "--json", "loop.agc"], {}),
        (["--ai", "--max-steps", "1000", "loop.agc"], {}),
        (["sub/boom.agc"], {}),
        (["--json", "sub/boom.agc"], {}),
        (["main.agc"], {"cwd": "sub"}),
        ([str(work / "sub" / "boom.agc")], {"cwd": "/"}),
        (["repl"], {"stdin": "xs = [1, 2]\nxs.size\nxs[5]\n:type xs\n:nope\n"}),
        (["repl", "--json"], {"stdin": "xs = [1, 2]\nxs.size\n"}),
        (["repl", "--nope"], {}),
    ]
    compiles = [
        (["compile", "args.agc", "-o", "out.agcb"], {"outputs": ["out.agcb"]}),
        (["compile", "sub/boom.agc", "-o", "out.agcb"], {"outputs": ["out.agcb"]}),
        (["compile", "tab.agc", "-o", "out.agcb"], {"outputs": ["out.agcb"]}),
        (["--json", "compile", "labels.agc", "-o", "out.agcb"], {"outputs": ["out.agcb"]}),
        (["compile", "ok.agc", "-o", "/nonexistent/folder/out.agcb"], {}),
    ]
    helps = [(["help", name] + flag, {}) for name in BUILTINS for flag in ([], ["--json"])]
    return {"options": [(arguments, {}) for arguments in OPTIONS], "diagnostics": diagnostics, "runs": runs,
            "compiles": compiles, "helps": helps}


def freeze():
    with tempfile.TemporaryDirectory(prefix="agentica-cli-forms-") as directory:
        workspace = Workspace(directory)
        frozen = {}
        for cases in groups(workspace.work).values():
            # The compile cases write the same name: one at a time.
            for arguments, options in cases:
                frozen[workspace.key(arguments, options)] = workspace.observe(arguments, **options)
        FROZEN.parent.mkdir(parents=True, exist_ok=True)
        FROZEN.write_text(json.dumps(frozen, indent=1, sort_keys=True, ensure_ascii=False) + "\n", encoding="utf-8")
        print("%d cases written to %s" % (len(frozen), FROZEN))


@pytest.fixture(scope="module")
def workspace(tmp_path_factory):
    return Workspace(tmp_path_factory.mktemp("agentica-cli-forms-"))


@pytest.fixture(scope="module")
def case_groups(workspace):
    return groups(workspace.work)


@pytest.fixture(scope="module")
def frozen():
    return json.loads(FROZEN.read_text(encoding="utf-8"))


def differences(workspace, frozen, cases, parallel=True):
    """The cases whose output is not the frozen one, as a message ('' when none differs)."""
    def compare(case):
        arguments, options = case
        expected = frozen.get(workspace.key(arguments, options))
        if expected is None:
            return "%s: no frozen output (python3 -m tests.test_cli_forms freeze)" % (arguments,)
        found = workspace.observe(arguments, **options)
        return None if found == expected else "%s\n  frozen: %r\n  found:  %r" % (arguments, expected, found)

    if parallel:
        with ThreadPoolExecutor(JOBS) as pool:
            found = list(pool.map(compare, cases))
    else:
        found = [compare(case) for case in cases]
    return "\n".join(line for line in found if line)


def test_every_frozen_case_is_still_a_case(workspace, case_groups, frozen):
    keys = {workspace.key(arguments, options)
            for cases in case_groups.values() for arguments, options in cases}
    assert sorted(set(frozen) - keys) == []


def test_options_commands_and_their_mistakes(workspace, case_groups, frozen):
    assert differences(workspace, frozen, case_groups["options"]) == ""


def test_every_diagnostic_form_of_every_stage(workspace, case_groups, frozen):
    assert differences(workspace, frozen, case_groups["diagnostics"]) == ""


def test_running_a_program_passes_arguments_standard_streams_and_the_exit_status(workspace, case_groups, frozen):
    assert differences(workspace, frozen, case_groups["runs"]) == ""


def test_compile_writes_a_file_or_says_why_not(workspace, case_groups, frozen):
    # The cases write the same name one after the other: one at a time.
    assert differences(workspace, frozen, case_groups["compiles"], parallel=False) == ""


def test_help_for_a_few_builtins_in_both_forms(workspace, case_groups, frozen):
    assert differences(workspace, frozen, case_groups["helps"]) == ""


def test_help_json_without_a_name_is_every_entry_as_help_name_json_prints_it(workspace):
    everything = workspace.observe(["help", "--json"])
    assert everything["code"] == 0 and workspace.observe(["--json", "help"]) == everything
    catalog = json.loads(everything["stdout"])
    names = [entry["name"] for entry in catalog]
    assert names == sorted(names) and len(set(names)) == len(names) and "String.split" in names

    def one(name):
        return json.loads(workspace.observe(["help", name, "--json"])["stdout"])

    with ThreadPoolExecutor(JOBS) as pool:
        single = list(pool.map(one, names))
    assert [entry for entry, found in zip(catalog, single) if entry != found] == []
    # A builtin with several forms keeps its `overloads`, as `help NAME --json` shows it; every other function has
    # its Ruby form (`ruby`, null for a builtin that is no method). A builtin type has a `kind` instead.
    assert any("overloads" in entry for entry in catalog)
    functions = [entry for entry in catalog if "kind" not in entry]
    assert [entry["name"] for entry in functions if "overloads" not in entry and "ruby" not in entry] == []
    # Private (`__`) names and std-only names stay out, as `help NAME` refuses them.
    assert not [name for name in names if name.startswith("__")] and "Http.get" not in names


# `help --json` lists the builtin types a program can name next to the functions, in the shape `help std/MODULE.NAME
# --json` gives a struct or an enum (#1532): a record with its fields, an enum with its variants, an opaque type
# alone. The std-only records (HttpWire.Request is HTTP.Request of std/http) stay out.
def test_help_json_lists_the_builtin_types_with_their_fields_and_variants(workspace):
    catalog = json.loads(workspace.observe(["help", "--json"])["stdout"])
    types = {entry["name"]: entry for entry in catalog if "kind" in entry}
    wanted = {"File.Info", "File.Handle", "JSON.Value", "JSON.Field", "Process.Options", "TaskExit", "Error"}
    assert wanted <= set(types)
    assert not [name for name in types if name.startswith(("HttpWire.", "LogRegistry."))]
    shapes = {"struct": {"fields"}, "enum": {"variants"}, "opaque": set()}
    for entry in types.values():
        assert set(entry) == {"name", "kind", "signature", "description"} | shapes[entry["kind"]], entry
        assert entry["description"] and entry["signature"].split(" ")[1].startswith(entry["name"]), entry
    info = types["File.Info"]
    assert (info["kind"], info["signature"]) == ("struct", "struct File.Info")
    assert info["fields"][1] == {"name": "size_bytes", "type": "Int", "default": None, "doc": None}
    assert types["Process.Options"]["fields"][0]["default"] == "30000"
    field = types["JSON.Field"]
    assert (field["kind"], field["signature"]) == ("enum", "enum JSON.Field[T]")
    assert [(variant["name"], variant["payload"]) for variant in field["variants"]] == [
        ("Absent", []), ("Null", []), ("Value", ["T"])]
    assert (types["File.Handle"]["kind"], types["JSON.Value"]["kind"]) == ("opaque", "opaque")


if __name__ == "__main__":
    if sys.argv[1:] == ["freeze"]:
        freeze()
    else:
        raise SystemExit("usage: poetry run python -m tests.test_cli_forms freeze")
