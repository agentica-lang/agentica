"""`std/analysis` (issue #524): the library answers the questions of `check`, `outline`, `type-at`, `symbol` and `refs`,
and the command line runs the same code, so the answers are the same bytes. The cases run a driver program (tests/
fixtures/analysis/driver.agc) that calls the library, and the CLI with `--json` on the same files, and compare both
streams. The driver is compiled once for the module (it compiles the core of the front end with it); each case is a run
of its bytecode. That cost bounds the breadth: a few questions of the spec tests of each command stand for them."""
import itertools
import json
import os
import re
import shutil
from pathlib import Path

import pytest
from hypothesis import given, settings, strategies as st

from tests.agentica_test import ROOT, SLOW, cli, compile_agc, run, run_vm, start_vm, vm_environment, write_files
from tests.test_spec_lint import BAD, GOOD, NESTED, in_block
from tests.test_spec_partial import APP, BAD_DECLARATIONS, FIXED, MODELS as PARTIAL_MODELS
from tests.test_spec_type_at import AGENTS, MODELS, ORDERS, where, write_agents

DRIVER = "tests/fixtures/analysis/driver.agc"
UTIL = "def twice(n: Int) -> Int\n  return n * 2\nend\n"
# `twice` is gone, so MAIN no longer checks against this one.
UTIL_RENAMED = "def doubled(n: Int) -> Int\n  return n * 2\nend\n"
MAIN = 'import Util from "util"\n\ndef run() -> Int\n  return Util.twice(2)\nend\n'
# Another body for `twice`: the same exports, another text.
UTIL_CHANGED = "def twice(n: Int) -> Int\n  return n + n\nend\n"
EXTRA = "def three() -> Int\n  return 3\nend\n"
USES_EXTRA = 'import Extra from "extra"\n\ndef run() -> Int\n  return Extra.three()\nend\n'
PARSE_ERROR = "def broken(\n"
TYPE_ERROR = 'def main() -> Void\n  x: Int = "a"\n  puts(x)\nend\n'
USES_BAD = 'import Bad from "bad_util"\n\ndef run() -> Int\n  return Bad.twice(2)\nend\n'
# Errors whose diagnostic carries what a round trip may lose: two labels, quotes in the help and a backslash; and a
# quote with a character outside ASCII in the message.
LABELLED = 'def main() -> Void\n  puts("tab\\there \\\\")\n  puts(1 + "a")\nend\n'
NON_ASCII = 'def main() -> Void\n  puts(\u00f1and\u00fa)\nend\n'
# Unsaved text that `symbol` and `refs` read in place of (or beside) the disk: a module the disk lacks, and a main.agc
# that calls `twice` twice.
FRESH = "def fresh(n: Int) -> Int\n  return n\nend\n"
TWICE_TWICE = 'import Util from "util"\n\ndef run() -> Int\n  return Util.twice(2) + Util.twice(3)\nend\n'
OPTIONS = "struct Options\n  name: String\n  retries: Int = 3\nend\n"
# The blocks of a native module (#1156): a struct, an enum, an alias, a resource and a `compute def`, in two blocks of
# one library and one of another, with the declaration order the checker asks for (the exports first).
NATIVE = """## A summary.
struct Summary
  count: Int
  mean: Float
end

enum Cell
  Empty
  Number(Float)
  Text(String)
end

struct Pair
  first: Cell
  second: Cell
end

type Rows = List[Map[String, Cell]]

extern module "stats"
  ## The count and mean of the values; none for no values.
  def summary(values: List[Float]) -> Optional[Summary]
  ## A pool of connections.
  resource Pool
  def rows(text: String) -> Result[Rows]
  def empty?(text: String) -> Bool
  resource Db
  compute def open(path: String) -> Result[Db]
  def count(db: Db, cell: Cell) -> Int
end

extern module "other"
  def twice(n: Int) -> Int
end

extern module "stats"
  def again(summary: Summary) -> Summary
end

def main() -> Void
end

private

extern module "pure"
  def pair(value: Pair) -> Int
end

extern module "ui"
  main def title(text: String) -> Void
end
"""
MISSING_IMPORT = 'import Nowhere from "nowhere"\n\ndef main() -> Void\n  puts("x")\nend\n'


@pytest.fixture(scope="module")
def driver(tmp_path_factory):
    work = tmp_path_factory.mktemp("agentica-analysis-")
    return compile_agc(DRIVER, work / "driver.agcb")


@pytest.fixture
def project(tmp_path):
    write_files(tmp_path, {
        "util.agc": UTIL, "main.agc": MAIN, "models.agc": MODELS, "orders.agc": ORDERS, "parse_error.agc": PARSE_ERROR,
        "type_error.agc": TYPE_ERROR, "missing_import.agc": MISSING_IMPORT, "uses_extra.agc": USES_EXTRA,
        "options.agc": OPTIONS,
        "bad_util.agc": 'def twice(n: Int) -> Int\n  return "a"\nend\n', "uses_bad.agc": USES_BAD,
    })
    return tmp_path


def library(driver, project, *words, flags=()):
    """The driver's (stdout, stderr) for `words`."""
    result = run_vm(driver, *flags, args=words, cwd=project, env=vm_environment())
    assert result.code == 0, result.stderr
    return result.stdout, result.stderr


def command_line(project, *words, stdin=None):
    result = run(cli() + ["--json", *words], cwd=project, env=vm_environment(), stdin=stdin)
    return result.stdout, result.stderr


def position(file, source, needle, inside=0):
    line, column = where(source, needle, inside)
    return file, str(line), str(column)


def asked(project, command, file, *rest):
    """The command line's answer to the question that the driver asks with the same words."""
    if command in ("type-at", "refs"):
        return command_line(project, command, ":".join([file, *rest]))
    if command == "symbol":
        return command_line(project, command, file, *rest)
    return command_line(project, command, file)


# An answer and a failure of each command: the command line calls the same library (compiler/app/cli_query.agc), and
# the answers themselves are the query specs' (tests/test_spec_type_at.py, test_spec_symbol.py, test_spec_refs.py).
PARITY = [
    ("check", "main.agc"),
    ("check", "parse_error.agc"),
    ("check", "missing_import.agc"),
    ("outline", "models.agc"),
    ("outline", "parse_error.agc"),
    ("type-at", *position("orders.agc", ORDERS, "user.age", 5)),
    ("type-at", *position("orders.agc", ORDERS, "1\nend")),
    ("type-at", *position("type_error.agc", TYPE_ERROR, "x: Int")),
    ("symbol", "make", "models.agc", "orders.agc"),
    ("symbol", "nothing", "models.agc"),
    ("symbol", "File.read", "models.agc"),
    ("refs", *position("orders.agc", ORDERS, "Models.make", 8)),
    ("refs", "parse_error.agc", "1", "1"),
]


@pytest.mark.parametrize("question", PARITY, ids=[" ".join(question) for question in PARITY])
def test_the_library_answers_with_the_bytes_the_command_line_prints(driver, project, question):
    command, file, *rest = question
    got = library(driver, project, command, file, *rest)
    expected = asked(project, command, file, *rest)
    assert got == expected
    assert got != ("", "")


def test_the_library_answers_inside_a_module_block_with_the_bytes_the_command_line_prints(driver, project):
    write_agents(project)
    questions = [("type-at", *position("agents.agc", AGENTS, "State(count")),
                 ("refs", *position("agents.agc", AGENTS, "total = n")),
                 ("refs", *position("agents.agc", AGENTS, "LIMIT if")),
                 ("refs", *position("agents.agc", AGENTS, "Counter\n")),
                 ("symbol", "Agents.Counter.start", "user.agc")]
    for command, file, *rest in questions:
        got = library(driver, project, command, file, *rest)
        assert got == asked(project, command, file, *rest), command
        assert '"agents.agc"' in got[0], command


def test_the_partial_answer_that_go_to_definition_asks_on_a_module_alias_is_the_imported_file(driver, project):
    # The language server answers textDocument/definition with Analysis.type_at_partial and its first definition.
    for needle, inside in (("Models.make", 0), ("import Models", 7)):
        at = position("orders.agc", ORDERS, needle, inside)
        out, err = library(driver, project, "type-at-partial", *at)
        assert (out, err) == command_line(project, "type-at", "--partial", ":".join(at))
        definition = json.loads(out)["definition"]
        assert (definition["kind"], definition["file"]) == ("module", "models.agc"), needle
        assert definition["name_span"]["range"]["start"] == {"line": 1, "column": 1}, needle


def test_the_library_outline_gives_the_default_of_a_field(driver, project):
    out, err = library(driver, project, "outline", "options.agc")
    fields = json.loads(out)["items"][0]["fields"]
    assert [(field["name"], field["default"]) for field in fields] == [("name", None), ("retries", "3")]


# A comparison with characters outside ASCII before it on its line.
LINT_AFTER_NON_ASCII = """def same(flag: Bool, text: String) -> Bool
  text == "\u00e9\U0001f600" and flag == true
end
"""


def linted(project, *files):
    """What `agentica lint --json` says of the files, in the form the driver prints: its stdout and its stderr."""
    out, err = "", ""
    for entry in json.loads(command_line(project, "lint", *files)[0])["files"]:
        if "diagnostic" in entry:
            err += json.dumps(entry["diagnostic"], separators=(",", ":"), ensure_ascii=False) + "\n"
        else:
            answer = {"file": entry["file"], "suggestions": entry["suggestions"]}
            out += json.dumps(answer, separators=(",", ":"), ensure_ascii=False) + "\n"
    return out, err


def test_the_library_gives_the_suggestions_of_the_command_line_lint(driver, project):
    write_files(project, {"bad.agc": BAD, "nested.agc": NESTED, "good.agc": GOOD,
                          "accents.agc": LINT_AFTER_NON_ASCII, "block.agc": in_block(BAD)})
    (project / "latin1.agc").write_bytes(b'def f() -> String = "\xe9"\n')
    # type_error.agc and missing_import.agc parse, so they are linted; parse_error.agc and latin1.agc have a diagnostic.
    files = ["bad.agc", "nested.agc", "good.agc", "accents.agc", "type_error.agc", "missing_import.agc", "block.agc",
             "parse_error.agc", "latin1.agc"]
    got = library(driver, project, *(word for file in files for word in ("lint", file)))
    assert got == linted(project, *files)
    answers = [json.loads(line) for line in got[0].splitlines()]
    assert [len(answer["suggestions"]) for answer in answers] == [12, 8, 0, 1, 0, 0, 12]
    column = where(LINT_AFTER_NON_ASCII, "flag == true")[1]
    assert answers[3]["suggestions"][0]["range"]["start"] == {"line": 2, "column": column}
    assert [json.loads(line)["code"] for line in got[1].splitlines()] == ["LEX-UNCLOSED-DELIMITER", "LEX-INVALID-UTF8"]


def test_lint_reads_the_buffer_and_names_the_file_as_the_other_answers_do(driver, project):
    write_files(project, {"edited.agc": GOOD, "text": NESTED})
    disk = linted(project, "edited.agc")
    # The cache that `refresh` fills does not hold the answer back: each lint is of the text of its moment.
    got = library(driver, project, "refresh", "edited.agc", "lint", "edited.agc", "update", "edited.agc", "text",
                  "lint", "edited.agc", "close", "edited.agc", "lint", "edited.agc")
    write_files(project, {"edited.agc": NESTED})
    buffered = linted(project, "edited.agc")
    assert got == (disk[0] + buffered[0] + disk[0], "")
    answer = json.loads(library(driver, project, "lint", "./edited.agc")[0])
    assert (answer["file"], answer["suggestions"][0]["file"]) == ("edited.agc", "./edited.agc")


def test_an_unreadable_file_or_a_bad_position_is_a_query_usage_diagnostic_in_that_file(driver, project):
    bad = [("outline", "nope.agc"), ("type-at", "nope.agc", "1", "1"), ("type-at", "main.agc", "0", "3")]
    bad += [("lint", "nope.agc"), ("refs", "nope.agc", "1", "1"), ("refs", "main.agc", "3", "0")]
    for words in bad:
        stdout, stderr = library(driver, project, *words)
        found = json.loads(stderr)
        assert (stdout, found["code"], found["file"]) == ("", "QUERY-USAGE", words[1])
    # A symbol query with a bad name or path names no file, and the library gives no usage help.
    for words in [("symbol", "make", "nope.agc"), ("symbol", "", "models.agc")]:
        stdout, stderr = library(driver, project, *words)
        assert (stdout, json.loads(stderr)["code"], json.loads(stderr)["file"]) == ("", "QUERY-USAGE", "<arguments>")
    # `check` does not stop at a missing file: it answers that the program does not pass.
    stdout, stderr = library(driver, project, "check", "nope.agc")
    assert (stdout, json.loads(stderr)["code"]) == ("", "QUERY-USAGE")


def test_a_diagnostic_with_every_note_reads_back_to_the_same_bytes(driver, project):
    every_note = {
        "code": "CHECK-TYPE-MISMATCH", "message": "quote \" backslash \\ newline \n \u00f1", "file": "a.agc",
        "key_path": "package.name",
        "range": {"start": {"line": 2, "column": 3}, "end": {"line": 2, "column": 9}},
        "expected": "Int", "actual": "String", "callee": "f(n: Int) -> Int", "function": "g() -> Void", "help": "h",
        "labels": [
            {"range": {"start": {"line": 1, "column": 1}, "end": {"line": 1, "column": 2}}, "text": "this is Int"},
            {"range": {"start": {"line": 4, "column": 5}, "end": {"line": 5, "column": 1}}, "text": "and this"},
        ],
    }
    (project / "note.json").write_text(json.dumps(every_note), encoding="utf-8")
    # Written back in the field order of the diagnostic record, as JSON writes a struct.
    order = ["code", "message", "file", "range", "key_path", "expected", "actual", "callee", "function", "help",
             "labels"]
    written = json.dumps({key: every_note[key] for key in order}, separators=(",", ":"), ensure_ascii=False) + "\n"
    assert library(driver, project, "diagnostic", "note.json") == (written, "")


ROUND_TRIPS = [("labelled.agc", LABELLED, '"labels":['), ("non_ascii.agc", NON_ASCII, "\u00f1")]


@pytest.mark.parametrize("name, text, note", ROUND_TRIPS, ids=[name for name, _text, _note in ROUND_TRIPS])
def test_a_diagnostic_of_check_written_as_json_and_read_again_is_the_same_value(driver, project, name, text, note):
    """struct -> JSON -> struct: the other direction of the test above, on a diagnostic that `check` returned."""
    write_files(project, {name: text})
    assert note in command_line(project, "check", name)[1]
    assert library(driver, project, "roundtrip", name) == ("true\n", "")


def test_tasks_ask_one_session_at_once_on_four_schedulers(driver, project):
    files = ["main.agc", "type_error.agc", "parse_error.agc", "missing_import.agc", "main.agc", "type_error.agc"]
    expected = ""
    for file in files:
        out, err = command_line(project, "check", file)
        expected += out or err
    got = library(driver, project, "update", "main.agc", "main.agc", "check-all", *files, flags=("--schedulers", "4"))
    assert got == (expected, "")


def test_a_buffer_gives_the_answers_that_stdin_gives_and_close_gives_the_disk_back(driver, project):
    write_files(project, {"unsaved.agc": TYPE_ERROR})
    stdin_forms = {
        "check": lambda file, rest: ["check", "--stdin", file],
        "outline": lambda file, rest: ["outline", "--stdin", file],
        "type-at": lambda file, rest: ["type-at", "--stdin", ":".join([file, *rest])],
    }
    for question in [("check", "main.agc"), ("outline", "main.agc"), ("type-at", "main.agc", "2", "12")]:
        command, file, *rest = question
        expected = command_line(project, *stdin_forms[command](file, rest), stdin=TYPE_ERROR)
        assert expected != ("", "")
        # The buffer is in the workspace the session opens with, or is put in later: the same answer.
        assert library(driver, project, "buffer", file, "unsaved.agc", *question) == expected
        assert library(driver, project, "update", file, "unsaved.agc", *question) == expected
    # What `update` stored, a later question reads back, and `close` gives the file back to the disk.
    assert library(driver, project, "update", "main.agc", "unsaved.agc", "check", "main.agc")[1] != ""
    closed = library(driver, project, "update", "main.agc", "unsaved.agc", "close", "main.agc", "check", "main.agc")
    assert closed == ('{"ok":true}\n', "")


# The questions about one file, each of which needs `twice` in line 1 and answers with the name it was asked by.
def questions_of(file):
    return ["check", file, "outline", file, "lint", file, "type-at", file, "2", "10", "refs", file, "1", "5",
            "type-at-partial", file, "2", "10", "refs-partial", file, "1", "5", "native-modules", file, "bodies", file]


@pytest.mark.parametrize("text", [UTIL.replace("return n * 2", "return n * 2 == true"), UTIL_CHANGED],
                         ids=["a type error", "a program that checks"])
def test_every_spelling_of_a_file_is_the_file_of_its_buffer(driver, project, text):
    (project / "app").mkdir()
    write_files(project / "app", {"main.agc": UTIL})
    write_files(project, {"text": text})
    file = "app/main.agc"
    (project / "door").symlink_to(project / "app", target_is_directory=True)
    (project / "other.agc").symlink_to(project / file)
    spelled = ["./app/main.agc", "app/../app/main.agc", "app//main.agc", str(project / file), "door/main.agc",
               "other.agc"]
    disk = [library(driver, project, *questions_of(name)) for name in spelled]
    asked = [library(driver, project, "update", file, "text", *questions_of(name)) for name in spelled]
    opened = [library(driver, project, "update", name, "text", *questions_of(file)) for name in spelled]
    # A cache filled from the disk does not answer for the buffer, whichever way the refreshes and questions spell it.
    cached = [library(driver, project, "refresh", file, "update", file, "text", "refresh", name, *questions_of(name))
              for name in spelled]
    closed = [library(driver, project, "update", file, "text", "close", name, "check", file) for name in spelled]
    # A search names the file as the buffer was given, and finds it once.
    found = [library(driver, project, "update", file, "text", "symbol", "twice", name) for name in [*spelled, "app"]]
    replaced = [library(driver, project, "update", file, "parse_error.agc", "update", name, "text", "check", file)
                for name in spelled]
    assert closed == [('{"ok":true}\n', "")] * len(spelled)
    write_files(project / "app", {"main.agc": text})
    assert asked == cached == [library(driver, project, *questions_of(name)) for name in spelled]
    assert opened == [library(driver, project, *questions_of(file))] * len(spelled)
    assert found == [library(driver, project, "symbol", "twice", file)] * len(found)
    assert replaced == [library(driver, project, "check", file)] * len(spelled)
    assert all(before != after for before, after in zip(disk, asked))


def test_a_path_that_goes_up_after_a_link_is_one_file_in_each_question_and_update(driver, project):
    (project / "far" / "in").mkdir(parents=True)
    write_files(project / "far", {"main.agc": UTIL})
    (project / "jump").symlink_to(project / "far" / "in", target_is_directory=True)
    passed, up = ('{"ok":true}\n', ""), "jump/../main.agc"
    failed = library(driver, project, "update", "main.agc", "type_error.agc", "check", "main.agc")
    assert json.loads(failed[1])["code"] == "CHECK-TYPE-MISMATCH"
    # A question reads what the system opens: Windows folds ".." as text, so it is main.agc there; elsewhere the path
    # goes up from the folder of the link, to far/main.agc.
    asked = library(driver, project, "update", "main.agc", "type_error.agc", "check", up)
    assert (asked == passed) == (os.name != "nt")
    # An update folds ".." as text, so the two below are one buffer and the last text wins.
    good, bad = "util.agc", "type_error.agc"
    named = json.dumps("./main.agc")
    again = library(driver, project, "update", up, good, "update", "main.agc", bad, "check", "./main.agc")
    assert (again[0], json.loads(again[1])) == ("", json.loads(failed[1].replace('"main.agc"', named)))
    assert library(driver, project, "update", up, bad, "update", "main.agc", good, "check", "./main.agc") == passed
    assert library(driver, project, "update", up, bad, "close", "main.agc", "check", "main.agc") == passed


def test_every_spelling_of_a_file_that_only_a_buffer_has_is_that_buffer(driver, project):
    write_files(project, {"text": UTIL_CHANGED})
    (project / "app").mkdir()
    (project / "door").symlink_to(project / "app", target_is_directory=True)
    names = {"app/new.agc": ["door/new.agc"], "new.agc": ["./new.agc", "app/../new.agc", str(project / "new.agc")], "none/new.agc": ["./none/new.agc"]}
    if os.name == "nt":
        names["new.agc"].append(".\\new.agc")
    for file, spelled in names.items():
        words = [["symbol", "twice", name] for name in spelled] + [questions_of(name) for name in spelled]
        asked = [library(driver, project, "update", file, "text", *question) for question in words]
        for first, second in [(file, spelled[0]), (spelled[0], file)]:
            kept = library(driver, project, "update", file, "text", "refresh", first, "keep", second)
            assert kept == ("kept\n", "")
        (project / file).parent.mkdir(exist_ok=True)
        write_files(project, {file: UTIL_CHANGED})
        assert asked == [library(driver, project, *question) for question in words]
        assert all(answer[0] != "" for answer in asked)


def test_symbol_and_refs_read_the_buffers_as_stdin_does(driver, project):
    (project / "fresh.agc").write_text(FRESH, encoding="utf-8")
    (project / "twice_twice.agc").write_text(TWICE_TWICE, encoding="utf-8")
    # A buffer of a module the disk lacks is searched first, with the paths or with `.`.
    for paths in [("models.agc",), ()]:
        expected = command_line(project, "symbol", "fresh", *paths, "--stdin", "fresh_buffer.agc", stdin=FRESH)
        assert json.loads(expected[0])["matches"][0]["module"] == "fresh_buffer.agc"
        got = library(driver, project, "buffer", "fresh_buffer.agc", "fresh.agc", "symbol", "fresh", *paths)
        assert got == expected
        later = library(driver, project, "update", "fresh_buffer.agc", "fresh.agc", "symbol", "fresh", *paths)
        assert later == expected
    # A position of an unsaved file: the buffer is the file whose imports are followed.
    file, line, column = position("main.agc", TWICE_TWICE, "Util.twice", 5)
    expected = command_line(project, "refs", "--stdin", f"{file}:{line}:{column}", stdin=TWICE_TWICE)
    assert len(json.loads(expected[0])["references"]) == 2
    assert library(driver, project, "buffer", file, "twice_twice.agc", "refs", file, line, column) == expected
    # `close` gives the disk back, which has one call of `twice`.
    closed = library(driver, project, "update", file, "twice_twice.agc", "close", file, "refs", file, line, column)
    assert closed == command_line(project, "refs", f"{file}:{line}:{column}")
    assert closed != expected


def test_symbol_searches_the_buffers_in_the_order_of_their_paths_not_of_their_updates(driver, project):
    (project / "dup.agc").write_text("def dup() -> Int\n  return 1\nend\n", encoding="utf-8")
    first = ("buffer", "a.agc", "dup.agc", "buffer", "b.agc", "dup.agc")
    before = library(driver, project, *first, "symbol", "dup", "models.agc")
    modules = [found["module"] for found in json.loads(before[0])["matches"]]
    assert modules == ["a.agc", "b.agc"]
    # `update` of the first buffer must not move it behind the second, and the order the buffers were opened in is not
    # the order of the answer either.
    assert library(driver, project, *first, "update", "a.agc", "dup.agc", "symbol", "dup", "models.agc") == before
    swapped = ("buffer", "b.agc", "dup.agc", "buffer", "a.agc", "dup.agc")
    assert library(driver, project, *swapped, "symbol", "dup", "models.agc") == before
    # A folder that only buffers make (the disk has no newdir) is not listed.
    stdout, stderr = library(driver, project, "buffer", "newdir/new.agc", "dup.agc", "symbol", "dup", "newdir")
    assert (stdout, json.loads(stderr)["code"]) == ("", "QUERY-USAGE")


def test_several_buffers_are_one_program_as_if_the_disk_held_them(driver, project):
    write_files(project, {"util_renamed.agc": UTIL_RENAMED, "util_original.agc": UTIL, "extra_text.agc": EXTRA})
    # The disk holds the old util.agc and has no extra.agc: the buffers are the edit of an imported module and a new one.
    got = library(
        driver, project, "update", "util.agc", "util_renamed.agc", "update", "extra.agc", "extra_text.agc",
        "check", "main.agc", "check", "uses_extra.agc",
    )
    write_files(project, {"util.agc": UTIL_RENAMED, "extra.agc": EXTRA})
    expected = [command_line(project, "check", file) for file in ("main.agc", "uses_extra.agc")]
    assert got == ("".join(out for out, _ in expected), "".join(err for _, err in expected))
    assert json.loads(got[1])["code"].startswith("CHECK-")
    # A later update of one file replaces the buffer, whichever way the file is spelled.
    again = library(driver, project, "update", "util.agc", "util_renamed.agc", "update", "./util.agc", "util_original.agc",
                    "check", "main.agc")
    write_files(project, {"util.agc": UTIL})
    assert again == command_line(project, "check", "main.agc") == ('{"ok":true}\n', "")


def test_outline_and_doc_refuse_the_private_core_as_they_refuse_a_missing_module(project):
    for command in ("outline", "doc"):
        refused = run(cli() + [command, "std/internal/compiler/syntax/ast"], cwd=project, env=vm_environment())
        missing = run(cli() + [command, "std/internal/compiler/syntax/nothing"], cwd=project, env=vm_environment())
        assert (refused.code, refused.stdout) == (missing.code, missing.stdout) != (0, "")
        assert run(cli() + [command, "std/queue"], cwd=project, env=vm_environment()).code == 0


def test_a_run_with_stdlib_reads_the_private_core_from_the_compiler_folder(project):
    """The bootstrap stages read std/ from a folder (`--stdlib`): std/internal/compiler/X is the file compiler/X."""
    uses = 'import Analysis from "std/analysis"\n\ndef main() -> Void\n  puts(Analysis.workspace().version)\nend\n'
    write_files(project, {"uses.agc": uses})
    stage = [str(ROOT / "compiler/modules/link.agc"), "--stdlib=" + str(ROOT / "stdlib"), "--ids", "uses.agc"]
    linked = run(cli() + stage, cwd=project, env=vm_environment())
    assert (linked.code, linked.stderr) == (0, "")
    modules = [line.split('"')[1] for line in linked.stdout.splitlines() if line.startswith("module ")]
    names = (ROOT / "stdlib" / "CORE").read_text(encoding="utf-8").split()
    assert modules[:2] == ["uses.agc", "std/analysis.agc"]
    core = [name for name in modules if name.startswith("std/internal/compiler/")]
    assert sorted(core) == sorted("std/internal/compiler/" + name for name in names)


def test_a_std_module_of_a_stdlib_folder_may_not_leave_std_with_dots(project):
    """`..` in a relative import of a std module is allowed only while the path stays in std/ (Paths.inside_std)."""
    stdlib = project / "lib"
    stdlib.mkdir()
    write_files(stdlib, {"a.agc": 'import X from "../x"\n\ndef f() -> Int\n  return 1\nend\n'})
    write_files(project, {"uses.agc": 'import A from "std/a"\n\ndef main() -> Void\nend\n'})
    stage = [str(ROOT / "compiler/modules/link.agc"), "--stdlib=" + str(stdlib), "--ids", "uses.agc"]
    linked = run(cli() + stage, cwd=project, env=vm_environment())
    assert (linked.code, linked.stderr) == (0, "")
    assert 'ERROR CHECK-IMPORT-PATH 0:1:1-21:2:1 "invalid library path" - file="std/a.agc"' in linked.stdout


def stats_of(stdout):
    """The `stats` lines of a driver run, as dicts of ints."""
    return [
        {key: int(value) for key, value in (pair.split("=") for pair in line.split())}
        for line in stdout.splitlines() if line.startswith("roots=")
    ]


def counted(stdout, *keys):
    """For each `stats` line, the values of `keys`."""
    return [tuple(line[key] for key in keys) for line in stats_of(stdout)]


REFRESHED = [
    ("check", "main.agc"),
    ("check", "parse_error.agc"),
    ("check", "missing_import.agc"),
    ("type-at", *position("orders.agc", ORDERS, "user.age", 5)),
]


@pytest.mark.parametrize("question", REFRESHED, ids=[" ".join(question) for question in REFRESHED])
def test_a_refresh_before_a_question_gives_the_answer_without_it_and_the_command_lines(driver, project, question):
    """A file that does not link (a parse error, a missing import) leaves the cache as it was; the question says why."""
    command, file, *rest = question
    got = library(driver, project, "refresh", file, command, file, *rest)
    assert got == asked(project, command, file, *rest)
    assert got == library(driver, project, command, file, *rest) != ("", "")


def test_symbol_and_refs_after_a_refresh_give_the_answers_of_the_command_line(driver, project):
    where_make = position("orders.agc", ORDERS, "Models.make", 8)
    got = library(driver, project, "refresh", "orders.agc", "refresh", "models.agc", "refs", *where_make)
    assert got == command_line(project, "refs", ":".join(where_make)) != ("", "")
    got = library(driver, project, "refresh", "orders.agc", "refresh", "models.agc", "symbol", "make", "models.agc", "orders.agc")
    assert got == command_line(project, "symbol", "make", "models.agc", "orders.agc") != ("", "")


def test_a_buffer_edit_and_a_close_check_a_root_again_and_a_root_that_does_not_reach_the_file_keeps_its_check(
    driver, project,
):
    write_files(project, {"util_changed.agc": UTIL_CHANGED})
    out, err = library(
        driver, project,
        "refresh", "main.agc", "stats",
        "refresh", "main.agc", "stats",
        "refresh", "models.agc", "stats",
        "update", "util.agc", "util_changed.agc", "refresh", "models.agc", "stats",
        "refresh", "main.agc", "stats",
        "close", "util.agc", "refresh", "main.agc", "stats",
        "refresh", "main.agc", "check", "main.agc",
    )
    assert (err, out.splitlines()[-1]) == ("", '{"ok":true}')
    # main.agc and util.agc are two files; models.agc is one. A second refresh walks and reuses everything; the buffer
    # of util.agc is one parse and one check again, and so is its close, with main.agc itself never parsed again.
    expected = [(1, 1, 2), (1, 1, 2), (2, 2, 3), (2, 2, 3), (2, 3, 4), (2, 4, 5)]
    assert counted(out, "roots", "checks", "parsed") == expected


def test_a_disk_edit_a_new_file_and_a_removed_file_are_seen_by_the_next_refresh_and_question(driver, project):
    write_files(project, {"util_changed.agc": UTIL_CHANGED, "extra_text.agc": EXTRA})
    out, err = library(
        driver, project,
        "refresh", "main.agc", "stats",
        "write", "util.agc", "util_changed.agc", "refresh", "main.agc", "stats",
        "refresh", "uses_extra.agc", "stats",
        "write", "extra.agc", "extra_text.agc", "refresh", "uses_extra.agc", "stats",
        "remove", "extra.agc", "check", "uses_extra.agc", "compare", "uses_extra.agc",
    )
    # The edit of util.agc is one parse and one check. uses_extra.agc has no extra.agc yet: the walk fails and the cache
    # stays as it was; once the file exists it is two parses and one check.
    assert counted(out, "roots", "checks", "parsed") == [(1, 1, 2), (1, 2, 3), (1, 2, 3), (2, 3, 5)]
    # The cached root of uses_extra.agc is not used once extra.agc is gone: the question reads the files again.
    assert json.loads(err)["code"] == "CHECK-IMPORT-IO"
    assert out.splitlines()[-1] == "same 0"


def test_a_manifest_that_appears_is_seen_by_the_next_question_though_the_root_is_cached(driver, project):
    write_files(project, {"bad.toml": 'name = "x"\n[dependencies\n'})
    out, err = library(
        driver, project, "refresh", "main.agc", "write", "agentica.toml", "bad.toml", "check", "main.agc", "stats",
        "compare", "main.agc",
    )
    assert json.loads(err)["code"] == "PKG-MANIFEST-INVALID"
    assert out.splitlines()[-1] == "same 0"
    assert counted(out, "roots", "checks") == [(1, 1)]


def test_a_style_rule_is_kept_with_the_root_and_a_manifest_that_changes_it_is_seen(driver, project):
    bare = "def main() -> Void\n  if true\n    puts(\"a\")\n  end\n  puts(\"b\")\nend\n"
    on = "[style]\nblank_line_after_end = true\n"
    write_files(project, {"styled.agc": bare, "on.toml": on, "off.toml": "[style]\nblank_line_after_end = false\n"})
    out, err = library(
        driver, project, "refresh", "styled.agc", "write", "agentica.toml", "on.toml", "refresh", "styled.agc", "stats",
        "check", "styled.agc", "stats", "refresh", "styled.agc", "stats", "write", "agentica.toml", "off.toml",
        "check", "styled.agc",
    )
    # The manifest changes what the modules are, so the refresh after it is a new program (two checks). The check and
    # the refresh that follow take that root from the cache (no new check) and report its stored problem; with the
    # manifest off again the root is no longer the cached one and the program passes.
    assert [json.loads(line)["code"] for line in err.splitlines()] == ["CHECK-BLANK-LINE-AFTER-END"]
    assert out.splitlines()[-1] == '{"ok":true}'
    assert counted(out, "roots", "checks") == [(1, 2), (1, 2), (1, 2)]


def test_a_refresh_that_cached_an_unused_variable_failure_is_checked_again_by_a_query_about_the_file(driver, project):
    """The refresh checks as `check` does and keeps the failure; a query about the file does not refuse the variable."""
    draft = "def f(n: Int) -> Int\n  later = n\n  return n + 1\nend\n"
    write_files(project, {"draft.agc": draft})
    at = position("draft.agc", draft, "n + 1")
    out, err = library(driver, project, "refresh", "draft.agc", "check", "draft.agc", "type-at", *at)
    # The check reads the failure the refresh kept; the query must not (its error would be a second line here), and
    # answers as the command line does.
    assert [json.loads(line)["code"] for line in err.splitlines()] == ["CHECK-UNUSED-VARIABLE"]
    assert out == command_line(project, "type-at", ":".join(at))[0] != ""


def test_two_spellings_of_one_file_keep_their_own_name_in_a_cached_diagnostic(driver, project):
    """real.agc and its link have one key; a root cached under one spelling must not answer for the other."""
    (project / "link.agc").symlink_to(project / "type_error.agc")
    for first, second in [("link.agc", "type_error.agc"), ("type_error.agc", "link.agc")]:
        cached = library(driver, project, "refresh", first, "check", second)
        assert cached == library(driver, project, "check", second) == command_line(project, "check", second)
        assert json.loads(cached[1])["file"] != ""


def test_at_most_sixteen_roots_are_kept_the_least_recently_refreshed_leaving_first(driver, project):
    names = [f"r{number}.agc" for number in range(18)]
    write_files(project, {name: f"def f{at}() -> Int\n  return {at}\nend\n" for at, name in enumerate(names)})
    words = [word for name in names for word in ("refresh", name)] + ["stats"]
    # r17 is the latest, so it stays; r0 left long ago and is checked again, which pushes r2 out; r2 is checked again.
    for name in ["r17.agc", "r0.agc", "r2.agc", "r17.agc"]:
        words += ["refresh", name, "stats"]
    out, err = library(driver, project, *words)
    assert err == ""
    # The parsed files are the sixteen of the roots kept.
    expected = [(16, 18, 16), (16, 18, 16), (16, 19, 16), (16, 20, 16), (16, 20, 16)]
    assert counted(out, "roots", "checks", "kept") == expected


def positions(source, *needles):
    return [str(number) for needle, inside in needles for number in where(source, needle, inside)]


def test_cached_answers_equal_uncached_answers_when_the_modules_move_in_the_id_space(driver, project):
    """Every edit of a buffer gives its file new ids above the others, so the files leave their order of ids; the
    answers must not notice, and the ids are numbered again from 0 when the gaps pass half of them."""
    extra = "\ndef extra() -> Int\n  return 1\nend\n"
    write_files(project, {"models_a.agc": "# one\n" + MODELS, "models_b.agc": MODELS + extra})
    words = ["refresh", "orders.agc", "stats"]
    for text in ["models_a.agc", "models_b.agc"] * 5:
        words += ["update", "models.agc", text, "refresh", "orders.agc", "stats"]
    asked_at = positions(
        ORDERS, ("user.age", 5), ("name.upcase", 6), ("Models.make", 8), ("1\nend", 0), ("Queue.new", 7),
        ("LIMIT. to_s", 2),
    )
    out, err = library(driver, project, *words, "compare", "orders.agc", *asked_at)
    assert (err, out.splitlines()[-1]) == ("", "same 6")
    lines = stats_of(out)
    # A program that checks again each time: one check for each refresh. The three files are parsed once, then models.agc
    # for each edit, and all three again when the ids pass twice the live ones.
    assert [line["checks"] for line in lines] == list(range(1, 12))
    assert lines[-1]["parsed"] > 3 + 10
    assert all(line["top"] <= 2 * line["live"] for line in lines)
    tops = [line["top"] for line in lines]
    assert any(after < before for before, after in zip(tops, tops[1:])), tops
    assert tops != sorted(tops)


# A module with a `comptime for`, whose copies take ids after the program's, and a root that uses it.
ROWS = ("struct Row\n  name: String\n  size: Int\nend\n\n"
        "def cells(row: Row) -> List[String]\n  out: List[String] = []\n  comptime for field in Row.members\n"
        "    out = out.push(\"#{field.name}=#{row[field]}\")\n  end\n\n  out\nend\n")
ROWS_MAIN = 'import Rows from "rows"\n\ndef main() -> Void\n  puts(Rows.cells(Rows.Row(name: "a", size: 1)))\nend\n'


def test_cached_answers_equal_uncached_answers_inside_a_comptime_loop_of_a_module_taken_from_the_cache(
    driver, project,
):
    edited = ROWS_MAIN.replace('"a"', '"b"')
    write_files(project, {"rows.agc": ROWS, "rows_main.agc": ROWS_MAIN, "rows_edited.agc": edited})
    asked_at = positions(ROWS, ("field.name", 7), ("row[field]", 1), ("out.push", 5))
    out, err = library(driver, project, "refresh", "rows_main.agc", "update", "rows_main.agc", "rows_edited.agc",
                       "refresh", "rows_main.agc", "compare", "rows.agc", *asked_at)
    assert (err, out.splitlines()[-1]) == ("", "same 3")
    got = library(driver, project, "refresh", "rows_main.agc", "type-at", *position("rows.agc", ROWS, "field.name", 7))
    assert got == asked(project, "type-at", *position("rows.agc", ROWS, "field.name", 7))
    assert '"String"' in got[0], got


# Three modules in a chain: REPORT imports SIZES, which imports SHAPES. SIZES has a constant read with a method, whose
# receiver gets an id past the ids of the parser.
SHAPES = "def scale(n: Int) -> Int\n  return n * 2\nend\n"
SIZES = ('import Shapes from "shapes"\n\n'
         "def area(n: Int) -> Int\n  return Shapes.scale(n) + LIMIT.to_s.length\nend\n\n"
         "private\n\n"
         "LIMIT = 5\n")
REPORT = 'import Sizes from "sizes"\n\ndef report() -> Int\n  return Sizes.area(3)\nend\n'
# `scale` takes another argument: SIZES, whose text did not change, no longer checks.
SHAPES_WIDER = "def scale(n: Int, by: Int) -> Int\n  return n * by\nend\n"


def test_a_refresh_after_an_edit_checks_only_the_modules_that_changed_or_import_one_and_answers_as_a_cold_check(
    driver, project,
):
    """The modules that did not change, with all they import, are not checked again; the others are, so an edit of
    an imported module still changes the diagnostic of the module that uses it."""
    edited = "# An edit.\n" + REPORT
    write_files(project, {
        "shapes.agc": SHAPES, "sizes.agc": SIZES, "report.agc": REPORT, "report_edit.agc": edited,
        "sizes_edit.agc": "# An edit.\n" + SIZES, "shapes_wider.agc": SHAPES_WIDER,
    })
    asked_at = positions(edited, ("Sizes.area", 6), ("(3)", 1))
    out, err = library(
        driver, project,
        "refresh", "report.agc", "stats",
        # Only the root changed: the two modules under it are taken.
        "update", "report.agc", "report_edit.agc", "refresh", "report.agc", "stats",
        # A module in the middle: the root imports it, so only SHAPES is taken.
        "update", "sizes.agc", "sizes_edit.agc", "refresh", "report.agc", "stats",
        # The leaf: every module imports it, directly or not, so none is taken, and SIZES does not check.
        "update", "shapes.agc", "shapes_wider.agc", "refresh", "report.agc", "stats",
        "check", "report.agc",
        # Back to the texts of the last program that checked: modules whose ids are still the ones of that program are
        # taken, though the root was not checked (the ids moved when the files were parsed again, so how many depends on
        # them).
        "update", "shapes.agc", "shapes.agc", "refresh", "report.agc", "stats",
        "compare", "report.agc", *asked_at,
    )
    lines = stats_of(out)
    assert [line["reused"] for line in lines[:4]] == [0, 2, 3, 3]
    assert lines[4]["reused"] > lines[3]["reused"]
    assert [line["checks"] for line in lines] == [1, 2, 3, 4, 5]
    wider = json.loads(err)
    assert (wider["code"], Path(wider["file"])) == ("CHECK-ARITY", project / "sizes.agc")
    assert out.splitlines()[-1] == "same 2"


BLOCKS_LIB = ('import X from "x"\n\n'
               "def total() -> Int = N.twice()\n\n"
               "private\n\n"
               "LIMIT = 2\n\n"
               "module M\n  def get() -> Int = BASE + X.n()\n\n"
               "  private\n\n"
               "  BASE = 10\nend\n\n"
               "module N\n  def twice() -> Int = M.get() * LIMIT\nend\n")
BLOCKS_USER = 'import Lib from "blocks_lib"\n\ndef main() -> Void\n  puts(Lib.total())\nend\n'


def test_a_module_block_is_checked_again_when_a_file_its_file_imports_changes_and_kept_with_its_file(driver, project):
    """A block has the imports of its file, so an edit below the file checks it again; when only a file above it
    changes, the file and its blocks are taken together and the answers are a cold check's."""
    user_edit = "# An edit.\n" + BLOCKS_USER
    write_files(project, {
        "x.agc": "def n() -> Int = 1\n", "x_string.agc": 'def n() -> String = "a"\n',
        "blocks_lib.agc": BLOCKS_LIB, "blocks_user.agc": BLOCKS_USER, "blocks_user_edit.agc": user_edit,
    })
    out, _err = library(
        driver, project,
        "refresh", "blocks_user.agc", "update", "blocks_user.agc", "blocks_user_edit.agc",
        "refresh", "blocks_user.agc", "stats", "compare", "blocks_user.agc",
        *positions(user_edit, ("Lib.total", 4)),
    )
    # x.agc, blocks_lib.agc and its two blocks are taken.
    assert stats_of(out)[0]["reused"] == 4
    assert out.splitlines()[-1] == "same 1"
    _out, err = library(driver, project, "refresh", "blocks_user.agc", "update", "x.agc", "x_string.agc",
                        "refresh", "blocks_user.agc", "check", "blocks_user.agc")
    mismatch = json.loads(err)
    assert (mismatch["code"], Path(mismatch["file"])) == ("CHECK-TYPE-MISMATCH", project / "blocks_lib.agc")


CHECKED_TOGETHER = ["main.agc", "type_error.agc", "orders.agc", "missing_import.agc", "main.agc"]


def checks_of(project, files):
    """What the command line prints for the `check` of each file, in order."""
    printed = ""
    for file in files:
        out, err = command_line(project, "check", file)
        printed += out or err
    return printed


def test_an_entry_adopted_by_a_new_session_is_taken_and_an_edit_checks_only_what_changed(driver, project):
    """The entry of a refreshed file, adopted by a session with no cache, is a hit; an edit that follows is a refresh
    that takes the unchanged modules from it, as it would in the session that made it; the answers are a cold check's."""
    edited = "# An edit.\n" + REPORT
    write_files(project, {
        "shapes.agc": SHAPES, "sizes.agc": SIZES, "report.agc": REPORT, "report_edit.agc": edited,
    })
    asked_at = positions(edited, ("Sizes.area", 6), ("(3)", 1))
    out, err = library(
        driver, project,
        "refresh", "report.agc", "keep", "report.agc",
        "fresh", "stats",
        "adopt", "report.agc", "stats",
        "refresh", "report.agc", "stats",
        "update", "report.agc", "report_edit.agc", "refresh", "report.agc", "stats",
        "compare", "report.agc", *asked_at,
    )
    assert (err, out.splitlines()[0], out.splitlines()[-1]) == ("", "kept", "same 2")
    assert counted(out, "roots", "checks", "reused", "parsed") == [
        (0, 0, 0, 0), (1, 0, 0, 0), (1, 0, 0, 0), (1, 1, 2, 1),
    ]


@pytest.mark.parametrize("edit", ["write", "update"], ids=["a disk edit", "a buffer"])
def test_a_stale_entry_is_adopted_and_the_answers_are_those_of_a_cold_check(driver, project, edit):
    """The entry was made while util.agc had `twice`; the file loses it before the adopt, on the disk or in a buffer,
    so main.agc no longer checks and the entry must not hide that."""
    write_files(project, {"util_renamed.agc": UTIL_RENAMED})
    out, err = library(
        driver, project,
        "refresh", "main.agc", "keep", "main.agc",
        edit, "util.agc", "util_renamed.agc",
        "fresh", "adopt", "main.agc",
        "check", "main.agc",
        "compare", "main.agc",
    )
    assert json.loads(err)["code"].startswith("CHECK-")
    assert out.splitlines()[-1] == "same 0"


def test_a_file_that_was_not_refreshed_or_did_not_link_has_no_entry(driver, project):
    out, err = library(
        driver, project,
        "keep", "main.agc", "refresh", "main.agc", "keep", "missing_import.agc", "refresh", "missing_import.agc",
        "keep", "missing_import.agc",
    )
    assert err == ""
    lines = out.splitlines()
    assert [line.split(" ")[0] for line in lines] == ["none", "none", "none"]


def test_tasks_share_entries_in_an_ats_table_and_answer_as_the_command_line_does(driver, project):
    """Four tasks each refresh a session of their own and publish the entry of their file; four more adopt the entries.
    No adopted session checks a program again, and each check is the command line's."""
    files = CHECKED_TOGETHER
    expected = checks_of(project, files)
    got = library(driver, project, "share", *files, flags=("--schedulers", "4"))
    # missing_import.agc does not link, so it has no entry; main.agc is in the table once.
    assert got == (expected + "entries=3 rechecks=0\n", "")


# A fourth module that the edits below do not touch, so it is taken from the last good program.
NAMES = 'def label() -> String\n  return "r"\nend\n'
REPORT_NAMED = (
    'import Names from "names"\nimport Sizes from "sizes"\n\n'
    "def report() -> Int\n  return Sizes.area(3) + Names.label().length\nend\n"
)


def test_a_question_without_a_refresh_and_the_partial_answers_take_the_unchanged_modules_and_equal_the_command_line(
    driver, project,
):
    """SIZES does not change, but the leaf it imports does, so SIZES no longer checks: the first problem is in a module
    that was not edited. NAMES is the module that is taken from the last program that checked."""
    write_files(project, {
        "shapes.agc": SHAPES, "sizes.agc": SIZES, "names.agc": NAMES, "report.agc": REPORT_NAMED,
        "shapes_wider.agc": SHAPES_WIDER,
    })
    line, column = positions(REPORT_NAMED, ("Sizes.area", 6))
    wider = ("update", "shapes.agc", "shapes_wider.agc")
    # A plain check with no refresh after the edit (the cache misses): it takes NAMES all the same.
    plain_out, plain_err = library(driver, project, "refresh", "report.agc", *wider, "check", "report.agc")
    # The cache after the refresh of the program that does not check: NAMES is taken, and the partial questions use it.
    answers = {}
    for command in ("type-at-partial", "refs-partial"):
        out, err = library(
            driver, project, "refresh", "report.agc", *wider, "refresh", "report.agc", "stats",
            command, "report.agc", line, column,
        )
        assert err == ""
        first, answers[command] = out.split("\n", 1)
        assert stats_of(first)[0]["reused"] == 1
    write_files(project, {"shapes.agc": SHAPES_WIDER})
    assert (plain_out, plain_err) == command_line(project, "check", "report.agc")
    assert json.loads(plain_err)["code"] == "CHECK-ARITY"
    for command, partial in (("type-at-partial", "type-at"), ("refs-partial", "refs")):
        cold = partial_cli(project, partial, "report.agc", line, column)
        assert (answers[command], "") == cold
        found = json.loads(answers[command])
        assert (found["partial"], found["diagnostics"][0]["code"]) == (True, "CHECK-ARITY")


def test_a_refreshed_session_is_asked_by_tasks_on_four_schedulers_with_the_answers_of_the_command_line(driver, project):
    files = CHECKED_TOGETHER
    expected = checks_of(project, files)
    got = library(
        driver, project, "refresh", "main.agc", "refresh", "orders.agc", "refresh", "type_error.agc",
        "check-all", *files, flags=("--schedulers", "4"),
    )
    assert got == (expected, "")


def edited_front_end(project):
    """A copy of compiler/ in `project`, and the text of two of its modules with a line added (edits that stay valid)."""
    shutil.copytree(ROOT / "compiler", project / "compiler")
    for name in ("syntax/source_file", "app/front_end_cli"):
        original = (ROOT / "compiler" / (name + ".agc")).read_text(encoding="utf-8")
        write_files(project, {name.replace("/", "_") + "_edit.agc": "## An edit.\n" + original})


@pytest.mark.slow
def test_cached_answers_equal_uncached_answers_over_the_front_end_with_modules_moved(driver, project):
    """compiler/front_end.agc is about a hundred modules; a check of it takes seconds, and the uncached side of the
    comparison runs it three times."""
    edited_front_end(project)
    source = (ROOT / "compiler/front_end.agc").read_text(encoding="utf-8")
    asked_at = positions(source, ("Inputs.read(", 7), ("Cli.run(settings", 4))
    out, err = library(
        driver, project,
        "refresh", "compiler/front_end.agc", "stats",
        "update", "compiler/syntax/source_file.agc", "syntax_source_file_edit.agc",
        "refresh", "compiler/front_end.agc", "stats",
        "update", "compiler/app/front_end_cli.agc", "app_front_end_cli_edit.agc",
        "refresh", "compiler/front_end.agc", "stats",
        "compare", "compiler/front_end.agc", *asked_at,
    )
    assert (err, out.splitlines()[-1]) == ("", "same 2")
    lines = stats_of(out)
    assert [line["checks"] for line in lines] == [1, 2, 3]
    # The second refresh parses only the module that changed.
    assert [after["parsed"] - before["parsed"] for before, after in zip(lines, lines[1:])] == [1, 1]
    # Modules that do not import an edited one are not checked again.
    reused = [after["reused"] - before["reused"] for before, after in zip(lines, lines[1:])]
    assert all(count > 0 for count in reused), reused


def partial_positions(source):
    """The (line, column) strings of names in `APP`: in a function that checks, in `broken`, and a declared function."""
    return [
        position("app.agc", source, needle, inside)[1:]
        for needle, inside in [("user.age + helper", 5), ("helper(2)", 0), ("count = user", 0), ('helper("no")', 0),
                               ("made = ", 0), ("user.age\n", 5)]
    ]


def partial_cli(project, command, file, line, column, *, stdin=None):
    words = [command, "--partial"] + (["--stdin"] if stdin is not None else []) + [f"{file}:{line}:{column}"]
    return command_line(project, *words, stdin=stdin)


@pytest.fixture
def partial_project(project):
    write_files(project, {"models.agc": PARTIAL_MODELS, "app.agc": APP, "fixed.agc": FIXED})
    write_files(project, {name: text for name, (text, _) in BAD_DECLARATIONS.items()})
    return project


def test_the_partial_answers_equal_the_command_line_while_the_plain_ones_fail(driver, partial_project):
    for line, column in partial_positions(APP):
        for command, partial in [("type-at", "type-at-partial"), ("refs", "refs-partial")]:
            got = library(driver, partial_project, partial, "app.agc", line, column)
            assert got == partial_cli(partial_project, command, "app.agc", line, column)
            assert got != ("", "")
            # The plain question still fails with the error of the function that does not check.
            plain = library(driver, partial_project, command, "app.agc", line, column)
            assert (plain[0], json.loads(plain[1])["code"]) == ("", "CHECK-TYPE-MISMATCH")
    good = library(driver, partial_project, "type-at-partial", "app.agc", *partial_positions(APP)[1])
    assert (json.loads(good[0])["partial"], len(json.loads(good[0])["diagnostics"])) == (True, 1)
    # A field of `broken` needs the types of every function: the first problem, as for the command line.
    field = library(driver, partial_project, "refs-partial", "app.agc", *partial_positions(APP)[5])
    assert (field[0], json.loads(field[1])["code"]) == ("", "CHECK-TYPE-MISMATCH")


def test_a_declaration_that_does_not_check_is_still_an_error_of_the_partial_answers(driver, partial_project):
    for name, (_text, code) in BAD_DECLARATIONS.items():
        for command, partial in [("type-at", "type-at-partial"), ("refs", "refs-partial")]:
            got = library(driver, partial_project, partial, name, "5", "5")
            assert got == partial_cli(partial_project, command, name, "5", "5")
            assert (got[0], json.loads(got[1])["code"]) == ("", code)
    nowhere = library(driver, partial_project, "type-at-partial", "nope.agc", "1", "1")
    assert (nowhere[0], json.loads(nowhere[1])["code"]) == ("", "QUERY-USAGE")


def test_a_refreshed_session_gives_the_partial_answers_of_one_with_no_cache_also_after_edits(driver, partial_project):
    asked_at = partial_positions(APP)
    # The cache holds the program of `app.agc` as failed, and of `fixed.agc` as checked: both are used.
    for file in ["app.agc", "fixed.agc"]:
        for line, column in asked_at:
            for command, partial in [("type-at", "type-at-partial"), ("refs", "refs-partial")]:
                got = library(driver, partial_project, "refresh", file, partial, file, line, column)
                assert got == partial_cli(partial_project, command, file, line, column)
    # A buffer that fixes `app.agc`, refreshed, then a buffer that breaks it again: the stale cache is not used.
    for command, partial in [("type-at", "type-at-partial"), ("refs", "refs-partial")]:
        line, column = asked_at[3]
        edits = ("buffer", "app.agc", "fixed.agc", "refresh", "app.agc")
        got = library(driver, partial_project, *edits, partial, "app.agc", line, column)
        assert got == partial_cli(partial_project, command, "app.agc", line, column, stdin=FIXED)
        assert "partial" not in json.loads(got[0])
        broken = (*edits, "update", "app.agc", "app.agc")
        again = library(driver, partial_project, *broken, partial, "app.agc", line, column)
        assert again == partial_cli(partial_project, command, "app.agc", line, column, stdin=APP)
        assert json.loads(again[0])["partial"] is True


def native_blocks(driver, project, path="natives.agc"):
    """The blocks of the answer of `native_modules` for `path`, by library."""
    out, err = library(driver, project, "native-modules", path)
    assert err == ""
    answer = json.loads(out)
    assert (answer["version"], answer["command"], answer["file"]) == (1, "native-modules", path)
    return answer, {block["library"]: block for block in answer["blocks"]}


def test_native_modules_lists_the_functions_resources_and_types_of_each_block(driver, project):
    write_files(project, {"natives.agc": NATIVE})
    answer, blocks = native_blocks(driver, project)
    assert [block["library"] for block in answer["blocks"]] == ["stats", "other", "pure", "ui"]
    stats, other, pure, ui = (blocks[name] for name in ("stats", "other", "pure", "ui"))
    assert [function["name"] for function in stats["functions"]] == ["summary", "rows", "empty?", "open", "count", "again"]
    summary = stats["functions"][0]
    assert (summary["mode"], summary["exported"], summary["doc"]) == (
        "short", True, "The count and mean of the values; none for no values.")
    assert summary["parameters"] == [{"name": "values", "type": "List[Float]"}]
    assert (summary["result"], summary["signature"], summary["types_in"], summary["types_out"]) == (
        "Optional[Summary]", "(List[Float]) -> Optional[Summary]", [], ["Summary"])
    rows = stats["functions"][1]
    # The alias is expanded, and the enum is reached through the collections.
    assert (rows["signature"], rows["types_in"], rows["types_out"], rows["exported"], rows["doc"]) == (
        "(String) -> Result[List[Map[String, Cell]]]", [], ["Cell"], True, None)
    opening, count = stats["functions"][3], stats["functions"][4]
    assert (opening["mode"], opening["signature"], opening["types_in"], opening["types_out"]) == (
        "dirty", "(String) -> Result[Db]", [], ["Db"])
    assert (count["signature"], count["types_in"], count["types_out"]) == ("(Db, Cell) -> Int", ["Db", "Cell"], [])
    # A type is read and made when both sides reach it, and a parameter's struct reaches the enum of its fields.
    again = stats["functions"][5]
    assert (again["types_in"], again["types_out"]) == (["Summary"], ["Summary"])
    pair = pure["functions"][0]
    assert (pair["types_in"], pair["types_out"], pair["exported"]) == (["Pair", "Cell"], [], False)
    assert [(resource["name"], resource["exported"], resource["doc"]) for resource in stats["resources"]] == [
        ("Pool", True, "A pool of connections."), ("Db", True, None)]
    # The types come once, in the order the functions meet them.
    assert [(item["kind"], item["name"], item["shape"]) for item in stats["types"]] == [
        ("struct", "Summary", "count: Int, mean: Float"), ("enum", "Cell", "Empty | Number(Float) | Text(String)")]
    assert stats["types"][1]["members"] == [
        {"name": "Empty", "types": []}, {"name": "Number", "types": ["Float"]}, {"name": "Text", "types": ["String"]}]
    assert stats["types"][0]["members"] == [
        {"name": "count", "types": ["Int"]}, {"name": "mean", "types": ["Float"]}]
    assert ui["functions"][0]["mode"] == "main"
    # The API: 1.7 for a main def, 1.2 for a resource, 1.1 for types alone, 1.0 for scalars alone. The second "stats" block joined the first.
    assert [block["api"] for block in (ui, stats, pure, other)] == [
        {"major": 1, "minor": minor} for minor in (7, 2, 1, 0)]
    assert [(item["name"], item["shape"]) for item in pure["types"]] == [
        ("Pair", "first: Cell, second: Cell"), ("Cell", "Empty | Number(Float) | Text(String)")]
    assert (other["types"], other["resources"]) == ([], [])
    # Places count from 1 and name the file of the answer.
    assert summary["name_span"]["file"] == "natives.agc"
    assert summary["name_span"]["range"]["start"] == {"line": 22, "column": 7}
    # A block range runs from its first declaration to the end of its last one (the start of the next line), without
    # `extern module` and `end`; the second "stats" block is inside it, so it covers the block of "other".
    assert (stats["span"]["range"]["start"]["line"], stats["span"]["range"]["end"]["line"]) == (22, 38)
    assert (other["span"]["range"]["start"]["line"], other["span"]["range"]["end"]["line"]) == (33, 34)


def test_native_modules_asks_for_api_1_6_for_a_list_of_float32(driver, project):
    clips = """struct Clip
  samples: List[Float32]
  rate: Int
end

extern module "audio"
  def energy(samples: List[Float32]) -> Float
end

extern module "wrapped"
  def rate(clip: Clip) -> Int
end

extern module "scalars"
  def twice(n: Int) -> Int
end

def main() -> Void
end
"""
    write_files(project, {"natives.agc": clips})
    _answer, blocks = native_blocks(driver, project)
    assert (blocks["audio"]["api"], blocks["wrapped"]["api"], blocks["scalars"]["api"]) == (
        {"major": 1, "minor": 6}, {"major": 1, "minor": 6}, {"major": 1, "minor": 0})
    assert blocks["audio"]["functions"][0]["signature"] == "(List[Float32]) -> Float"


def test_native_modules_gives_the_diagnostic_of_a_file_that_does_not_check_or_cannot_be_read(driver, project):
    write_files(project, {"natives.agc": NATIVE.replace("List[Float]", "Task[Int]")})
    out, err = library(driver, project, "native-modules", "natives.agc")
    assert (out, json.loads(err)["code"]) == ("", "CHECK-NATIVE-TYPE")
    out, err = library(driver, project, "native-modules", "absent.agc")
    assert (out, json.loads(err)["code"]) == ("", "QUERY-USAGE")


def test_native_modules_names_the_types_of_an_imported_file_by_their_bare_names(driver, project):
    shapes = "struct Point\n  x: Int\n  y: Int\nend\n"
    block = 'import Shapes from "shapes"\n\nextern module "demo"\n  def flip(point: Shapes.Point) -> Shapes.Point\nend\n'
    write_files(project, {"shapes.agc": shapes, "natives.agc": block})
    _answer, blocks = native_blocks(driver, project)
    function = blocks["demo"]["functions"][0]
    assert (function["signature"], function["types_in"], function["types_out"]) == (
        "(Point) -> Point", ["Point"], ["Point"])
    assert [(item["name"], item["shape"]) for item in blocks["demo"]["types"]] == [("Point", "x: Int, y: Int")]


def test_a_file_with_no_native_module_has_no_blocks(driver, project):
    answer, _blocks = native_blocks(driver, project, "util.agc")
    assert answer["blocks"] == []


def compiled_signatures(project):
    """The signature strings that `compile` writes for the native module calls of `natives.agc`."""
    out = project / "natives.agcb"
    result = run(cli() + ["compile", "natives.agc", "-o", str(out)], cwd=project, env=vm_environment())
    assert (result.code, result.stderr) == (0, "")
    return [text.decode() for text in re.findall(rb"(?:compute |main )?module [{(][^\x00-\x1f]*", out.read_bytes())]


def test_every_shape_and_signature_of_the_query_is_what_the_lowering_writes(driver, project):
    """The VM compares these strings byte for byte, so a generator's must be the compiler's: each function's signature
    is the text the lowering writes for it, "module {S<index>=SHAPE}...(PARAMS) -> RESULT NAME LIBRARY", the index
    being the place of the type in the program's tables."""
    write_files(project, {"natives.agc": NATIVE})
    _answer, blocks = native_blocks(driver, project)
    written = compiled_signatures(project)
    assert len(written) == 9
    for library, block in blocks.items():
        types = {item["name"]: item for item in block["types"]}
        resources = {item["name"] for item in block["resources"]}
        for function in block["functions"]:
            # The blocks of the signature are the types of the parameters and the result, in the lowering's order.
            wanted = []
            for name in {*function["types_in"], *function["types_out"]}:
                if name in resources:
                    wanted.append(("R", name))
                else:
                    item = types[name]
                    wanted.append(("S" if item["kind"] == "struct" else "E", item["shape"]))
            tail = " %s %s" % (function["name"], library)
            kind = {"short": "", "dirty": "compute ", "main": "main "}[function["mode"]]
            matching = [text for text in written if text.startswith(kind + "module ") and text.endswith(function["signature"] + tail)]
            assert len(matching) == 1, (function["name"], written)
            found = re.findall(r"\{([SER])\d*=([^}]*)\}", matching[0])
            assert sorted(found) == sorted(wanted), function["name"]
            assert matching[0].count("{") == len(wanted)


def test_the_api_versions_of_a_block_are_those_of_the_native_header():
    """The least minor version of each feature is a constant of the compiler, up to the header's version (1.3 added
    an_blocking, which a block does not show)."""
    header = (ROOT / "vm" / "agentica_native.h").read_text(encoding="utf-8")
    shape = (ROOT / "compiler" / "check" / "native_shape.agc").read_text(encoding="utf-8")
    major, minor = (int(re.search(r"#define AN_API_%s (\d+)" % name, header).group(1)) for name in ("MAJOR", "MINOR"))
    constants = {name: int(value) for name, value in re.findall(r"^(API_\w+) = (\d+)$", shape, re.M)}
    assert constants["API_MAJOR"] == major and constants["API_MINOR_RESOURCES"] <= minor
    # The header comment names each minor version up to the header's own.
    comment = header[:header.index("*/")]
    assert max(int(n) for n in re.findall(r"\(1\.(\d+)\)", comment)) == minor
    # The comment of the header says which minor version added what.
    assert constants["API_MINOR_TYPES"] == int(re.search(r"enums\s+(?:\*\s+)?\(1\.(\d)\)", header).group(1))
    assert constants["API_MINOR_RESOURCES"] == int(re.search(r"resources\s+(?:\*\s+)?\(1\.(\d)\)", header).group(1))
    assert constants["API_MINOR_FLOAT32"] == int(re.search(r"List\[Float32\][^()]*\(1\.(\d)\)", header).group(1))
    assert constants["API_MINOR_MAIN"] == int(re.search(r"AN_MAIN\s+(?:\*\s+)?\(1\.(\d)\)", header).group(1))
    assert constants["API_MINOR_WAKER"] == int(re.search(r"an_waker\s+(?:\*\s+)?\(1\.(\d)\)", header).group(1))


# The bodies of `bodies` (#1159): a little of every node of the first subset, beside the readers of std/binary.
BODIES = """import Util from "util"

def first_or[T](item: Optional[T], fallback: T) -> T
  return item.unwrap_or(fallback)
end

private

enum Shape
  Dot
  Square(Int)
  Pair(Shape, Shape)
end

def size(shape: Shape) -> Int
  case shape
    Shape.Square(side) if side > 0 -> return side * side
    Shape.Pair(Shape.Dot, _) -> return 1
    Shape.Pair(left, right) -> return size(left) + size(right)
    _ -> return 0
  end
end

def sign(n: Int, label: Optional[String]) -> String
  total = Util.twice(n)
  total = -total
  if not (total < 0)
    return "zero"
  elsif total == -1
    return "#{total}"
  else
    case label
      some(text) -> return text
      none -> return "negative"
    end
  end
end

def count(n: Int) -> Int
  while n > 0
    return n
  end
  return 0
end

def clamp(n: Int) -> Int
  return 0 if n < 0
  return n
end

def bump(xs: List[Int]) -> List[Int]
  f = ->(x: Int) { x + 1 }
  xs.map do |x| f.call(x) end
end
"""


# Two imported files that both define `twice`, a default argument, `_ =`, the literal that only fits under its minus,
# `try` and `case` as values, `and`, and an index into a List and a Map.
CALLS = """import A from "a"
import B from "b"

def scale(x: Int, by: Int = 2) -> Int
  return x * by
end

def use(n: Int, xs: List[Int], m: Map[String, Int], text: String) -> Result[Int]
  _ = scale(n)
  low = -9223372036854775808
  both = n > 0 and n < 10
  total = A.twice(n) + B.twice(xs[0]) + m["a"] + low
  parsed = try text.to_i
  kind = case parsed
    0 -> "zero"
    _ -> "many"
  end
  return ok(kind.size)
end
"""


def type_text(type):
    """A type of `bodies` as `Result[Int]`, or `-` for none."""
    if type["kind"] == "none":
        return "-"
    args = ",".join(type_text(arg) for arg in type["args"])
    return type["name"] + (f"[{args}]" if args else "")


def tree_text(node, depth=1):
    """One line for `node` and each of its children: `kind type text=... target=... new @line:column-line:column`."""
    start, end = node["range"]["start"], node["range"]["end"]
    words = [node["kind"], type_text(node["type"])]
    words += [f"{key}={node[key]!r}" for key in ("text", "target") if node[key]]
    words += ["new"] if node["new"] else []
    words.append(f"@{start['line']}:{start['column']}-{end['line']}:{end['column']}")
    lines = ["  " * depth + " ".join(words)]
    for child in node["children"]:
        lines += tree_text(child, depth + 1)
    return lines


def bodies_of(driver, project, path):
    """The answer of `bodies` for `path`, and its functions by name."""
    out, err = library(driver, project, "bodies", path)
    assert err == ""
    answer = json.loads(out)
    assert (answer["version"], answer["command"], answer["file"]) == (1, "bodies", path)
    return answer, {function["name"]: function for function in answer["functions"]}


def readers_tree(functions):
    """The tree of the readers that the Lean translator starts from, as the golden binary_readers.tree writes it."""
    lines = []
    for name in ("read_u16_le", "load16_le", "window"):
        function = functions[name]
        params = ", ".join(f"{param['name']}: {type_text(param['type'])}" for param in function["params"])
        result = type_text(function["result"])
        lines.append(f"{function['linked']} exported={function['exported']} ({params}) -> {result}")
        for node in function["body"]:
            lines += tree_text(node)
    return "\n".join(lines) + "\n"


def test_bodies_give_the_typed_tree_of_the_binary_readers(driver, project):
    # A copy of std/binary as a file of the disk; the golden is the tree of the readers that the Lean translator starts
    # from, so a change of their source or of the shape shows here.
    shutil.copy(ROOT / "stdlib" / "binary.agc", project / "binary.agc")
    _answer, functions = bodies_of(driver, project, "binary.agc")
    golden = ROOT / "tests" / "fixtures" / "analysis" / "binary_readers.tree"
    assert readers_tree(functions) == golden.read_text()


def test_bodies_read_a_std_module_as_the_binary_carries_it(driver, project):
    # `std/binary` is the module of the binary, not a file of the disk: the same tree as its copy, named by its key.
    (project / "std").mkdir()
    (project / "std" / "binary.agc").write_text('def read_u16_le(data: Bytes) -> Int = 0\n')
    out, err = library(driver, project, "bodies", "std/binary")
    answer = json.loads(out)
    assert (err, answer["file"], answer["modules"]) == ("", "std/binary.agc", [{"prefix": "", "file": "std/binary.agc"}])
    functions = {function["name"]: function for function in answer["functions"]}
    golden = ROOT / "tests" / "fixtures" / "analysis" / "binary_readers.tree"
    assert readers_tree(functions) == golden.read_text()
    assert all(function["pure"] for function in answer["functions"])
    # A module of std/internal/ is private to std/, and a missing one cannot be read.
    for path in ("std/internal/compiler/analysis/bodies", "std/absent"):
        out, err = library(driver, project, "bodies", path)
        assert (out, json.loads(err)["code"]) == ("", "QUERY-USAGE")
    # A relative import of a std/ module is the binary's too, not a file of the folder std/ of the disk.
    (project / "std" / "internal").mkdir()
    (project / "std" / "internal" / "websocket.agc").write_text('def broken() -> Int = "no"\n')
    out, err = library(driver, project, "bodies", "std/http")
    assert err == "" and "std/internal/websocket.agc" in [module["file"] for module in json.loads(out)["modules"]]
    # A buffer with a std/ name is a file like any other.
    (project / "one.agc").write_text("def one() -> Int = 1\n")
    out, err = library(driver, project, "buffer", "std/binary.agc", "one.agc", "bodies", "std/binary.agc")
    assert (err, [function["name"] for function in json.loads(out)["functions"]]) == ("", ["one"])


# Purity through calls into another file, a cycle, function values (a parameter, a field, one given to a builtin, a
# Lazy terminal), a reference `&name`, a loop, an extern function, file and channel sources and an ATS read.
PURITY = """import Util from "util_log"

struct Handler
  run: Fn[Int, Int]
end

extern module "other"
  def twice(n: Int) -> Int
end

def add(a: Int, b: Int) -> Int = a + b

def outer(n: Int) -> Int = middle(n)

def middle(n: Int) -> Int = Util.log("#{n}")

def ping(n: Int) -> Int
  return 0 if n == 0
  pong(n - 1)
end

def pong(n: Int) -> Int = ping(n)

def apply(f: Fn[Int, Int]) -> Int = f.call(1)

def refs(xs: List[Int]) -> List[Int] = xs.map(&touch)

def touch(x: Int) -> Int
  return x if File.read_text("x").ok?
  0
end

def loop(n: Int) -> Int
  total = 0
  while total < n
    total += Util.log("a")
  end
  total
end

def native(n: Int) -> Int = twice(n)

def field(h: Handler) -> Int = h.run(1)

def lines(path: String) -> Lazy[String] = File.foreach(path)

def drain(ch: Channel[Int]) -> Lazy[Int] = ch.lazy(100)

def peek(t: ATS[String, Int]) -> Bool = t.has_key?("a")

def map_with(xs: List[Int], f: Fn[Int, Int]) -> List[Int] = xs.map(f)

def head(source: Lazy[String]) -> Result[List[String]] = source.first(1)

def steps() -> Result[List[Int]] = [1, 2].lazy.map { |x| x + 1 }.to_a

def token() -> Ref = Ref.new()
"""


def test_bodies_say_why_a_function_is_not_pure(driver, project):
    write_files(project, {"util_log.agc": "def log(text: String) -> Int\n  puts(text)\n  return 1\nend\n",
                          "purity.agc": PURITY})
    answer, functions = bodies_of(driver, project, "purity.agc")
    prefix = next(module["prefix"] for module in answer["modules"] if module["file"] == "util_log.agc")
    reasons = {name: (function["pure"], [(reason["effect"], reason["call"], reason["range"]["start"]["line"],
                                          reason["through"]) for reason in function["impure"]])
               for name, function in functions.items()}
    puts = ("stdout", "puts", 2)
    read = ("filesystem", "File.read_text", 29)
    assert reasons == {
        "add": (True, []),
        "outer": (False, [(*puts, ["middle", f"{prefix}log"])]),
        "middle": (False, [(*puts, [f"{prefix}log"])]),
        "ping": (True, []),
        "pong": (True, []),
        "apply": (False, [("function-value", "call", 24, [])]),
        "refs": (False, [(*read, ["touch"])]),
        "touch": (False, [(*read, [])]),
        "loop": (False, [(*puts, [f"{prefix}log"])]),
        "native": (False, [("native", "twice", 41, [])]),
        "field": (False, [("function-value", "call", 43, [])]),
        "lines": (False, [("filesystem", "File.foreach", 45, [])]),
        "drain": (False, [("concurrency", "Channel.lazy", 47, [])]),
        "peek": (False, [("concurrency", "ATS.has_key?", 49, [])]),
        "map_with": (False, [("function-value", "List.map", 51, [])]),
        "head": (False, [("function-value", "Lazy.first", 53, [])]),
        "steps": (False, [("function-value", "Lazy.to_a", 55, [])]),
        "token": (False, [("concurrency", "Ref.new", 57, [])]),
    }


# The builtins of the families that touch the machine or other tasks whose catalog row lists no effect, and why each
# is pure. Any other such row must be a key of SHARED_STATE in compiler/analysis/purity.agc: a new row fails here until
# someone decides.
PURE_SYSTEM_ROWS = {
    "Channel.address": "a send-only reference, data",
    "Channel.new": "a new channel, read only through effects",
    "ATS.new": "a new table, read only through SHARED_STATE or effects",
    "HttpWire.chunk": "decodes bytes it is given",
    "HttpWire.chunk_read": "the next state from a struct; std made the read",
    "HttpWire.chunked": "a new state",
    "HttpWire.encode_request": "text from its arguments",
    "HttpWire.encode_response": "text from its arguments",
    "HttpWire.error_answer": "a value from its arguments",
    "System.Profile.measure": "runs its block, which is walked; the profile is a trace",
    "System.signal_number": "a constant of the OS",
    "Task.id": "a field of the task value",
    **{f"Time.{name}": "a value or a calendar fact from its Int arguments; no clock" for name in (
        "Date.days_in_month", "Date.leap?", "Date.new", "DateTime.new", "NaiveDateTime.new", "TimeOfDay.new")},
    **{f"Time.{name}": "a conversion of its arguments; no clock" for name in (
        "at", "at_us", "DateTime.getlocal", "DateTime.getutc", "DateTime.naive_of", "DateTime.to_date",
        "DateTime.to_i", "DateTime.to_us", "NaiveDateTime.assume_offset", "NaiveDateTime.to_date")},
    **{f"Time.{kind}.{name}": "the text of a value, or the value of a text; no clock" for kind in (
        "Date", "TimeOfDay", "NaiveDateTime", "DateTime") for name in ("format_iso8601", "iso8601", "strftime")},
    **{f"Time.{name}": "arithmetic, a comparison or a calendar fact of its arguments; no clock" for name in (
        "Date.add_days", "NaiveDateTime.add_days", "DateTime.add_days", "NaiveDateTime.add_us", "DateTime.add_us",
        "Date.days_between", "DateTime.us_between", "NaiveDateTime.us_between", "compare", "compare_naive",
        "compare_date", "compare_time", "Date.cwday", "Date.yday")},
    **{f"__lazy_{step}": "a step of a Lazy (a terminal is function-value)" for step in (
        "chunk_while", "count", "each", "find", "flat_map", "group", "list", "map", "produce", "range", "reduce",
        "test", "to_a", "with_index", "zlib")},
}
SYSTEM_FAMILIES = ("File", "Dir", "Path", "System", "Process", "Channel", "ATS", "Task", "HttpWire", "TCP", "TLS",
                   "Time", "Random", "GC")


def test_every_system_builtin_with_no_effect_is_shared_state_or_reviewed():
    # The catalog as compiler/catalog/catalog.agc prints it (test_frontend_catalog.py keeps the golden equal to it).
    catalog = (ROOT / "tests" / "fixtures" / "frontend" / "catalog" / "catalog.text").read_text(encoding="utf-8")
    effects = {}
    for name, listed in re.findall(r"^  (\S+?)\(.* effects=\[(.*?)\] desc=", catalog, re.M):
        effects[name] = effects.get(name, "") + listed
    purity = (ROOT / "compiler" / "analysis" / "purity.agc").read_text(encoding="utf-8")
    table = purity[purity.index("SHARED_STATE"):]
    shared = set(re.findall(r'"([^"]+)": "[a-z]+"', table[:table.index("}")]))
    silent = {name for name, listed in effects.items()
              if listed == "" and (name.split(".")[0] in SYSTEM_FAMILIES or name.startswith("__lazy_"))}
    assert sorted(silent - shared - set(PURE_SYSTEM_ROWS)) == []
    assert sorted(name for name in shared | set(PURE_SYSTEM_ROWS) if effects.get(name, "x") != "") == []


# Builtins written in Agentica: one called twice, one under a `while`, one that takes a block, a Lazy source and a Lazy
# terminal.
PRELUDE_CALLS = """def total(xs: List[Int]) -> Int = xs.sum

def pick(o: Optional[Int]) -> Int = o.unwrap_or(0)

def where(xs: List[Int]) -> Optional[Int] = xs.find_index { |x| x > 1 }

def looped(xs: List[Int], n: Int) -> Int
  count = 0
  while count < n
    count += xs.sum + xs.tally.size
  end
  count
end

def lines(path: String) -> Lazy[String] = File.foreach(path)

def listed(xs: List[Int]) -> Result[List[Int]] = xs.lazy.to_a
"""


def test_bodies_give_the_prelude_functions_their_calls_run(driver, project):
    write_files(project, {"prelude_calls.agc": PRELUDE_CALLS})
    answer, functions = bodies_of(driver, project, "prelude_calls.agc")
    total = functions["total"]["body"][0]["children"][0]
    assert (total["target"], total["prelude"]) == ("List.sum", "@prelude::list::sum_int")
    assert functions["total"]["span"]["file"] == "prelude_calls.agc"
    prelude = {function["linked"]: function for function in answer["prelude"]}
    # Each once, in the order first called; a call under `while` counts.
    assert list(prelude) == ["@prelude::list::sum_int", "@prelude::optional::unwrap_or",
                             "@prelude::list::find_index", "@prelude::list::tally", "@prelude::lazy::from_file",
                             "@prelude::lazy::to_a", "@prelude::lazy::from_list"]
    tally = prelude["@prelude::list::tally"]
    assert (tally["name"], tally["span"]["file"], tally["exported"]) == ("tally", "<prelude>/list.agc", False)
    source = (ROOT / "stdlib" / "prelude" / "list.agc").read_text(encoding="utf-8").splitlines()
    assert source[tally["name_span"]["range"]["start"]["line"] - 1].startswith("def tally")
    assert type_text(tally["params"][0]["type"]) == "List[K]"
    # The prelude bodies are pure or not as any function: from_file reads a file, find_index calls its block.
    assert [(name, function["pure"]) for name, function in prelude.items()] == [
        ("@prelude::list::sum_int", True), ("@prelude::optional::unwrap_or", True),
        ("@prelude::list::find_index", False), ("@prelude::list::tally", True), ("@prelude::lazy::from_file", False),
        ("@prelude::lazy::to_a", False), ("@prelude::lazy::from_list", True)]
    # A terminal pulls from its source, which may read a file: it is never pure.
    assert [reason["effect"] for reason in prelude["@prelude::lazy::to_a"]["impure"]] == ["function-value"]
    assert [reason["effect"] for reason in prelude["@prelude::lazy::from_file"]["impure"]] == ["filesystem"]
    assert functions["lines"]["impure"][0]["effect"] == "filesystem"


# The nodes past the first subset: loops, collections, structs, variants, fields, function values, ranges, types,
# constants and regexes.
REST = """import Regex from "std/regex"

LIMIT = 3

struct Point
  x: Int
  y: Int
end

struct Handler
  run: Fn[Int, Int]
end

enum Shape
  Dot
  Square(Int)
end

def loops(xs: List[Int]) -> Int
  total = 0
  for x in xs
    next if x < 0
    break if x > LIMIT
    total += x
  end
  total
end

def values(p: Point, h: Handler) -> List[Int]
  q = p.with(x: 1)
  m = {"a": Point(x: q.x, y: 2).y}
  f = &loops
  g = ->(n: Int) { n + 1 }
  _ = Shape.Square(2)
  _ = 1..3
  _ = /a+/i
  [f.call([1]), g.call(m["a"]), h.run(3), Point.members.size, p.to_s.size, [1].map(&Int.abs)[0]]
end
"""


LAST_IF = """def pick() -> Void
  xs = [1].map do |n|
    if n > 1
      "a"
    else
      "b"
    end
  end
  puts(xs)
  [1].each do |n|
    if n > 1
      puts("a")
    else
      puts("b")
    end
  end
  task = Task.spawn do
    if xs.size > 1
      1
    else
      2
    end
  end
  _ = task
  Task.spawn do
    if xs.size > 1
      3
    else
      puts("c")
    end
  end
end
"""


def test_bodies_give_a_type_to_an_if_that_gives_the_value_of_its_block(driver, project):
    def ifs(node):
        return [type_text(node["type"])] * (node["kind"] == "if") + [t for child in node["children"] for t in ifs(child)]

    write_files(project, {"last_if.agc": LAST_IF})
    _answer, functions = bodies_of(driver, project, "last_if.agc")
    assert [found for node in functions["pick"]["body"] for found in ifs(node)] == ["String", "-", "Int", "-"]


def test_bodies_describe_the_rest_of_the_tree(driver, project):
    write_files(project, {"rest.agc": REST})
    answer, functions = bodies_of(driver, project, "rest.agc")
    loop = functions["loops"]["body"][1]
    assert (loop["kind"], loop["text"], type_text(loop["type"])) == ("for", "x", "Int")
    assert [child["kind"] for child in loop["children"]] == ["local", "block"]
    statements = loop["children"][1]["children"]
    assert [branch["children"][1]["children"][0]["kind"] for branch in
            (statements[0]["children"][0], statements[1]["children"][0])] == ["next", "break"]
    assert statements[1]["children"][0]["children"][0]["children"][1]["kind"] == "constant"
    body = functions["values"]["body"]
    update, struct = body[0]["children"][0], body[1]["children"][0]["children"][0]["children"][1]["children"][0]
    assert (update["kind"], [(n["kind"], n["text"]) for n in update["children"]]) == (
        "with", [("local", "p"), ("named", "x")])
    assert (struct["kind"], struct["target"], [n["text"] for n in struct["children"]]) == ("struct", "Point", ["x", "y"])
    assert struct["children"][0]["children"][0]["kind"] == "field"
    assert body[1]["children"][0]["kind"] == "map" and body[1]["children"][0]["children"][0]["kind"] == "entry"
    assert (body[2]["children"][0]["kind"], body[2]["children"][0]["target"]) == ("function", "loops")
    lam = body[3]["children"][0]
    assert (lam["kind"], lam["text"], [(n["kind"], n["text"], type_text(n["type"])) for n in lam["children"][:1]]) == (
        "lambda", "lambda", [("param", "n", "Int")])
    variant, span, regex = (node["children"][0] for node in body[4:7])
    assert (variant["kind"], variant["target"]) == ("variant", "Shape.Square")
    assert (span["kind"], span["text"]) == ("range", "..")
    assert (regex["kind"], regex["text"], regex["children"][0]["kind"]) == ("regex", "/a+/i", "call")
    items = body[7]["children"][0]["children"]
    assert [(n["kind"], n["text"]) for n in items[:3]] == [("invoke", "call"), ("invoke", "call"), ("invoke", "run")]
    assert [(n["children"][0]["kind"], n["children"][0]["text"]) for n in items[3:5]] == [
        ("method", "members"), ("method", "to_s")]
    assert items[3]["children"][0]["children"][0]["kind"] == "type"
    # A reference to a builtin runs a function of the prelude, which the answer lists.
    reference = items[5]["children"][0]["children"][1]
    assert (reference["kind"], reference["target"]) == ("function", "Int.abs")
    assert reference["prelude"] in [function["linked"] for function in answer["prelude"]]


def test_bodies_walk_a_large_module(driver, project):
    # The case over every Ast.Expr and Ast.Stmt in bodies.agc has no catch-all, so a new node fails to compile there;
    # this walks std/http, which uses most of the language, to see the answer's kinds in one real module.
    out, err = library(driver, project, "bodies", "std/http")
    answer = json.loads(out)

    def kinds(node):
        return {node["kind"]} | {kind for child in node["children"] for kind in kinds(child)}

    found = {kind for function in answer["functions"] + answer["prelude"] for node in function["body"]
             for kind in kinds(node)}
    assert err == "" and {"while", "for", "lambda", "struct", "list", "field"} <= found


# Named arguments run in the order written (#1594): b before a, the block after `initial`.
NAMED_ORDER = """def sub2(a: Int, b: Int) -> Int = a - b

def use(x: Int, data: Bytes) -> Int = sub2(b: x + 9223372036854775807, a: data[5])

def red(xs: List[Int]) -> Int = xs.reduce(initial: 0) do |acc, v| acc + v end
"""


def test_bodies_give_call_arguments_in_the_order_they_run(driver, project):
    write_files(project, {"named_order.agc": NAMED_ORDER})
    _answer, functions = bodies_of(driver, project, "named_order.agc")
    call = functions["use"]["body"][0]["children"][0]
    assert [(child["kind"], child["text"], child["children"][0]["kind"]) for child in call["children"]] == [
        ("named", "b", "op"), ("named", "a", "call")]
    reduce = functions["red"]["body"][0]["children"][0]
    assert [(child["kind"], child["text"]) for child in reduce["children"]] == [
        ("local", "xs"), ("named", "initial"), ("named", "block")]


def test_bodies_name_each_module_a_nested_import_reaches(driver, project):
    (project / "lib").mkdir()
    write_files(project, {
        "lib/inner.agc": 'import Binary from "std/binary"\n\n'
                         'def first(data: Bytes) -> UInt8 = Binary.read_u8(data, 0).unwrap_or(0)\n',
        "outer.agc": 'import Inner from "lib/inner"\n\ndef go(data: Bytes) -> UInt8 = Inner.first(data)\n',
    })
    answer, functions = bodies_of(driver, project, "outer.agc")
    files = {module["prefix"]: module["file"] for module in answer["modules"]}
    assert sorted(files.values()) == ["lib/inner.agc", "outer.agc", "std/binary.agc"]
    target = functions["go"]["body"][0]["children"][0]["target"]
    assert files[target.split("::")[0] + "::"] == "lib/inner.agc"


def test_bodies_resolve_calls_bindings_and_patterns(driver, project):
    write_files(project, {"shapes.agc": BODIES})
    answer, functions = bodies_of(driver, project, "shapes.agc")
    assert [(function["name"], function["exported"]) for function in answer["functions"]] == [
        ("first_or", True), ("size", False), ("sign", False), ("count", False), ("clamp", False), ("bump", False)]
    generic = functions["first_or"]
    assert generic["generics"] == ["T"]
    assert [param["type"] for param in generic["params"]] == [
        {"kind": "builtin", "name": "Optional", "args": [{"kind": "var", "name": "T", "args": []}]},
        {"kind": "var", "name": "T", "args": []}]
    assert generic["body"][0]["children"][0]["target"] == "Optional.unwrap_or"
    # A case with a guard, a nested pattern and a recursive call; the pattern names have the payload types.
    case = functions["size"]["body"][0]
    assert [child["kind"] for child in case["children"]] == ["local", "arm", "arm", "arm", "arm"]
    guarded = case["children"][1]
    assert [part["kind"] for part in guarded["children"]] == ["variant", "guard", "block"]
    square = guarded["children"][0]
    assert (square["target"], square["type"]["kind"], square["type"]["name"]) == ("Shape.Square", "enum", "Shape")
    slots = [(slot["kind"], slot["text"], slot["type"]["name"]) for slot in square["children"]]
    assert slots == [("bind", "side", "Int")]
    nested = case["children"][2]["children"][0]["children"]
    assert [(slot["kind"], slot["target"]) for slot in nested] == [("variant", "Shape.Dot"), ("skip", "")]
    recursive = case["children"][3]["children"][1]["children"][0]["children"][0]
    assert (recursive["kind"], recursive["text"]) == ("op", "+")
    assert [call["target"] for call in recursive["children"]] == ["size", "size"]
    # A new local and a change of it, a call into another file by its linked name, `not`, unary minus and `if`.
    sign = functions["sign"]["body"]
    bindings = [(node["kind"], node["text"], node["new"], type_text(node["type"])) for node in sign[:2]]
    assert bindings == [("let", "total", True, "Int"), ("let", "total", False, "Int")]
    assert re.fullmatch(r"@\d+::twice", sign[0]["children"][0]["target"])
    assert sign[1]["children"][0]["kind"] == "neg"
    branches = sign[2]["children"]
    assert [child["kind"] for child in branches] == ["branch", "branch", "block"]
    assert branches[0]["children"][0]["kind"] == "not"
    optional = branches[2]["children"][0]["children"]
    assert [arm["children"][0]["target"] for arm in optional[1:]] == ["some", "none"]
    assert optional[0]["type"]["name"] == "Optional"
    # A loop: its condition, then its block.
    loop = functions["count"]["body"][0]
    assert (loop["kind"], [child["kind"] for child in loop["children"]], loop["range"]["start"]) == (
        "while", ["op", "block"], {"line": 40, "column": 3})
    # A guard is an `if` whose branch is [condition, block], as written out; the block is the statement before the
    # condition, so the two do not overlap.
    guard = functions["clamp"]["body"][0]
    condition, block = guard["children"][0]["children"]
    assert (guard["kind"], condition["kind"], block["kind"]) == ("if", "op", "block")
    assert (block["range"]["start"], block["range"]["end"], condition["range"]["start"]) == (
        {"line": 47, "column": 3}, {"line": 47, "column": 11}, {"line": 47, "column": 15})
    # A lambda and a block are both `lambda`, told apart by their text.
    lambdas = [line.split()[2] for node in functions["bump"]["body"] for line in tree_text(node) if " lambda " in line]
    assert lambdas == ["text='lambda'", "text='block'"]


# The same def with its values given by `return` and as the last expressions (#1287).
EXPLICIT_RETURNS = """def sign(n: Int) -> String
  if n > 0
    return "plus"
  else
    case n
      0 -> return "zero"
      _ -> return "minus"
    end
  end
end
"""


def test_bodies_show_a_last_expression_as_the_return_it_stands_for(driver, project):
    implicit = EXPLICIT_RETURNS.replace("return ", "")
    write_files(project, {"explicit.agc": EXPLICIT_RETURNS, "implicit.agc": implicit})
    _answer, explicit_functions = bodies_of(driver, project, "explicit.agc")
    _answer, implicit_functions = bodies_of(driver, project, "implicit.agc")

    def without_ranges(node):
        return {**{key: value for key, value in node.items() if key not in ("range", "children")},
                "children": [without_ranges(child) for child in node["children"]]}

    explicit_body = explicit_functions["sign"]["body"]
    implicit_body = implicit_functions["sign"]["body"]
    assert [without_ranges(node) for node in implicit_body] == [without_ranges(node) for node in explicit_body]
    # A `return` with no keyword covers its value: `"plus"` on line 3.
    plus = implicit_body[0]["children"][0]["children"][1]["children"][0]
    assert (plus["kind"], plus["range"]["start"], plus["range"]["end"]) == (
        "return", {"line": 3, "column": 5}, {"line": 3, "column": 11})


def test_bodies_give_the_diagnostic_of_a_file_that_does_not_check_or_cannot_be_read(driver, project):
    out, err = library(driver, project, "bodies", "type_error.agc")
    assert (out, json.loads(err)["code"]) == ("", "CHECK-TYPE-MISMATCH")
    out, err = library(driver, project, "bodies", "absent.agc")
    assert (out, json.loads(err)["code"]) == ("", "QUERY-USAGE")


def test_bodies_name_the_modules_defaults_and_values_a_translator_needs(driver, project):
    twice = "def twice(n: Int) -> Int\n  return n {} n\nend\n"
    write_files(project, {"a.agc": twice.format("*"), "b.agc": twice.format("+"), "calls.agc": CALLS})
    answer, functions = bodies_of(driver, project, "calls.agc")
    # A linked name `@N::` is found in `modules`: the two `twice` are two files.
    files = {module["prefix"]: module["file"] for module in answer["modules"]}
    body = functions["use"]["body"]
    total = body[3]["children"][0]
    left = total["children"][0]["children"][0]
    targets = [call["target"] for call in left["children"]]
    assert [files[""]] + [files[target.split("::")[0] + "::"] for target in targets] == ["calls.agc", "a.agc", "b.agc"]
    # A call leaves out a parameter with a default: the parameter holds it.
    scale = functions["scale"]["params"]
    assert [[(node["kind"], node["text"]) for node in param["default"]] for param in scale] == [[], [("int", "2")]]
    assert type_text(scale[1]["default"][0]["type"]) == "Int"
    assert (body[0]["kind"], body[0]["text"], len(body[0]["children"][0]["children"])) == ("discard", "_", 1)
    low = body[1]["children"][0]
    assert (low["kind"], low["text"], type_text(low["type"])) == ("int", "-9223372036854775808", "Int")
    both = body[2]["children"][0]
    assert (both["kind"], [side["text"] for side in both["children"]]) == ("and", [">", "<"])
    index_list, index_map = left["children"][1]["children"][0], total["children"][0]["children"][1]
    assert [(node["kind"], type_text(node["children"][0]["type"])) for node in (index_list, index_map)] == [
        ("index", "List[Int]"), ("index", "Map[String,Int]")]
    parsed = body[4]["children"][0]
    assert (parsed["kind"], type_text(parsed["type"]), parsed["children"][0]["target"]) == ("try", "Int", "String.to_i")
    # A case as a value: its type, and the last node of each arm's block is the arm's value.
    case = body[5]["children"][0]
    values = [arm["children"][-1]["children"][-1]["text"] for arm in case["children"][1:]]
    assert (type_text(case["type"]), values) == ("String", ["zero", "many"])
    function = json.loads(library(driver, project, "bodies", "calls.agc")[0])["functions"][0]
    assert function["span"]["file"] == function["name_span"]["file"] == "calls.agc"
    assert function["name_span"]["range"] == {"start": {"line": 4, "column": 5}, "end": {"line": 4, "column": 10}}


# Generic calls: a function, a call nested in another, a type inferred from a lambda, a builtin of the catalog and a
# call inside a generic function, whose type argument is the caller's own type parameter.
GENERICS = """def wrap[T](item: T) -> List[T]
  return [item]
end

def apply[A, B](item: A, f: Fn[A, B]) -> B
  return f.call(item)
end

def again[T](item: T) -> List[T]
  return wrap(item)
end

def use(xs: List[Int]) -> List[String]
  nested = wrap(wrap(1))
  label = apply(2, ->(n: Int) { n.to_s })
  _ = nested
  return xs.map do |x| "#{x}#{label}" end
end
"""


def test_bodies_give_the_type_arguments_of_each_generic_call(driver, project):
    write_files(project, {"generics.agc": GENERICS})
    _answer, functions = bodies_of(driver, project, "generics.agc")
    body = functions["use"]["body"]
    outer = body[0]["children"][0]
    inner = outer["children"][0]
    assert [type_text(arg) for arg in outer["type_args"]] == ["List[Int]"]
    assert [type_text(arg) for arg in inner["type_args"]] == ["Int"]
    applied = body[1]["children"][0]
    assert (applied["target"], [type_text(arg) for arg in applied["type_args"]]) == ("apply", ["Int", "String"])
    mapped = body[3]["children"][0]
    assert (mapped["target"], [type_text(arg) for arg in mapped["type_args"]]) == ("List.map", ["Int", "String"])
    # A call of a function with no type parameters has none; in a generic function the argument is its own variable.
    assert body[1]["children"][0]["children"][0]["type_args"] == []
    assert functions["again"]["body"][0]["children"][0]["type_args"] == [{"kind": "var", "name": "T", "args": []}]


# A value of each generated type, and the type as `type_text` writes it.
VALUES = st.recursive(
    st.sampled_from([("1", "Int"), ('"a"', "String"), ("true", "Bool")]),
    lambda inner: st.one_of(
        inner.map(lambda value: (f"[{value[0]}]", f"List[{value[1]}]")),
        inner.map(lambda value: (f"some({value[0]})", f"Optional[{value[1]}]")),
        inner.map(lambda value: (f'{{"k": {value[0]}}}', f"Map[String,{value[1]}]")),
        inner.map(lambda value: (f"ok({value[0]})", f"Result[{value[1]}]")),
    ),
    max_leaves=4,
)

# The calls made with a value `v` of type `T`, and the type arguments each binds: a generic function, and builtins whose
# rules solve their variables each their own way.
GENERIC_CALLS = [
    ("wrap({v})", lambda t: [t]),
    ("[{v}].first", lambda t: [t]),
    ("some({v}).unwrap_or({v})", lambda t: [t]),
    ('{{"k": {v}}}.get("k")', lambda t: ["String", t]),
]


# A new file name for each example, so no answer comes from the cache of an earlier one.
SERVED = itertools.count()


@pytest.fixture(scope="module")
def bodies_server(driver, tmp_path_factory):
    """One driver VM that answers `bodies` for each path written to its stdin, in its own directory."""
    work = tmp_path_factory.mktemp("agentica-bodies-")
    vm = start_vm(driver, "serve", stdin=True, cwd=work)
    yield vm, work
    vm.close_stdin()
    vm.wait()


def served(bodies_server, source):
    """The `bodies` answer of the serving VM for SOURCE, written to a file of a new name."""
    vm, work = bodies_server
    name = f"served_{next(SERVED)}.agc"
    write_files(work, {name: source})
    vm.process.stdin.write((name + "\n").encode())
    vm.process.stdin.flush()
    answer = vm.next_line()
    assert not answer.startswith("error "), (source, answer)
    return json.loads(answer)


@settings(max_examples=200 if SLOW else 20)
@given(values=st.lists(VALUES, min_size=1, max_size=4))
def test_bodies_type_arguments_are_the_types_of_the_values_given(bodies_server, values):
    # The oracle is the generator: each call binds its variables to the type it built the value of.
    lines = [f"  _ = {call.format(v=value)}" for value, _ in values for call, _ in GENERIC_CALLS]
    source = GENERICS.split("def apply")[0] + "def use() -> Void\n" + "".join(line + "\n" for line in lines) + "end\n"
    use = [function for function in served(bodies_server, source)["functions"] if function["name"] == "use"][0]
    found = [[type_text(arg) for arg in node["children"][0]["type_args"]] for node in use["body"]]
    assert found == [types(type) for _, type in values for _, types in GENERIC_CALLS], source



# The properties of `Analysis.bodies` (#1159): the arguments of a call come in the order written, which is the order
# they run (#1594); and for `pure`, a program of arithmetic, `if`, `case` and calls, recursion and cycles included, is
# pure; one call of a builtin with an effect makes every function that reaches it impure, with that effect and the
# chain of calls, and leaves the others pure. The prelude of the answer has each function the calls run, once, in the
# order of the calls.

EFFECTS = [
    ('puts("x")', "stdout", "puts"),
    ('_ = File.read_text("x")', "filesystem", "File.read_text"),
    ("_ = Time.now_ms()", "clock", "Time.now_ms"),
    ("_ = Random.int(1, 9)", "random", "Random.int"),
]


@st.composite
def programs(draw):
    """The calls of each function f0..fN, and maybe one effect: the function that makes it and which one."""
    count = draw(st.integers(1, 5))
    calls = [draw(st.lists(st.integers(0, count - 1), max_size=3, unique=True)) for _ in range(count)]
    effect = draw(st.none() | st.tuples(st.integers(0, count - 1), st.integers(0, len(EFFECTS) - 1)))
    return calls, effect


def source(calls, effect):
    lines = []
    for at, callees in enumerate(calls):
        called = " + ".join(f"f{callee}(n - 1)" for callee in callees) or "1"
        lines.append(f"def f{at}(n: Int) -> Int")
        if effect is not None and effect[0] == at:
            lines.append("  " + EFFECTS[effect[1]][0])
        lines += ["  if n <= 0", f"    return {at}", "  end", "  case n % 2",
                  f"    0 -> return n + {called}", f"    _ -> return n * {at + 2}", "  end", "end", ""]
    return "\n".join(lines)


def chain(calls, start, goal):
    """The shortest chain of calls from `start` to `goal` (the functions after `start`), or None."""
    paths = {start: []}
    queue = [start]
    for at in queue:
        if at == goal:
            return paths[at]
        for callee in calls[at]:
            if callee not in paths:
                paths[callee] = paths[at] + [callee]
                queue.append(callee)
    return None


@given(programs())
def test_one_effect_makes_impure_exactly_the_functions_that_reach_it(bodies_server, program):
    calls, effect = program
    functions = {function["name"]: function for function in served(bodies_server, source(calls, effect))["functions"]}
    for at in range(len(calls)):
        function = functions[f"f{at}"]
        path = None if effect is None else chain(calls, at, effect[0])
        if path is None:
            assert (function["pure"], function["impure"]) == (True, [])
        else:
            _, kind, call = EFFECTS[effect[1]]
            reasons = [(reason["effect"], reason["call"], reason["through"]) for reason in function["impure"]]
            assert (function["pure"], reasons) == (False, [(kind, call, [f"f{step}" for step in path])])


PRELUDE_SNIPPETS = ["xs.sum", "xs.tally.size", "xs.uniq.size", "o.unwrap_or(0)", "xs.find_index { |x| x > 1 }.unwrap_or(0)",
                    "xs.group_by { |x| x % 2 }.size", "xs.max.unwrap_or(0)", "1"]


@given(st.lists(st.sampled_from(PRELUDE_SNIPPETS), min_size=1, max_size=6))
def test_the_prelude_has_each_function_the_calls_run_once_in_call_order(bodies_server, snippets):
    text = "".join(f"def g{at}(xs: List[Int], o: Optional[Int]) -> Int = {snippet}\n\n"
                   for at, snippet in enumerate(snippets))
    answer = served(bodies_server, text)

    def named(node):
        found = [node["prelude"]] if node["prelude"] else []
        return found + [name for child in node["children"] for name in named(child)]

    called = [name for function in answer["functions"] for node in function["body"] for name in named(node)]
    assert [function["linked"] for function in answer["prelude"]] == list(dict.fromkeys(called))
    assert all(function["span"]["file"].startswith("<prelude>/") for function in answer["prelude"])


@given(st.integers(1, 4).flatmap(lambda count: st.tuples(st.integers(0, count), st.permutations(range(count)))))
def test_call_arguments_come_in_the_order_written(bodies_server, shape):
    """`f(x0, x1, pN: ..., pM: ...)`: the first `positional` written by place, the rest by name in any order."""
    positional, order = shape
    count = len(order)
    params = ", ".join(f"p{at}: Int" for at in range(count))
    named = [at for at in order if at >= positional]
    written = [f"{at} + 1" for at in range(positional)] + [f"p{at}: {at} + 1" for at in named]
    text = f"def f({params}) -> Int = 0\n\ndef g() -> Int = f({', '.join(written)})\n"
    function = next(f for f in served(bodies_server, text)["functions"] if f["name"] == "g")
    children = function["body"][0]["children"][0]["children"]
    expected = [("op", "+", at) for at in range(positional)] + [("named", f"p{at}", at) for at in named]

    def value(child):
        return child["children"][0] if child["kind"] == "named" else child

    assert all(child["text"] != "" for child in children if child["kind"] == "named")
    assert [(child["kind"], child["text"], int(value(child)["children"][0]["text"])) for child in children] == expected
    starts = [(child["range"]["start"]["line"], child["range"]["start"]["column"]) for child in children]
    assert starts == sorted(starts)
