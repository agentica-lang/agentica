"""The cache of checked modules of `agentica check` and `agentica type-at` (issue #630), through the CLI.

The rule under test is that the cache changes the time and nothing else: a run with the cache cold, a run with it warm
and a run with `--no-cache` give the same exit status and the same bytes, for `check`, `type-at` and `outline`, whatever
was edited or damaged since the entries were written. A hit is proved without timing: an entry is changed to say
something false about a constant, and only a run that read the entry shows it. The layout of an entry is in
compiler/modules/check_cache.agc.
"""
import copy
import ctypes
import hashlib
import json
import os
import re
import shutil
import stat
import time
from concurrent.futures import ThreadPoolExecutor

import pytest

from tests.agentica_test import POSIX_PYTHON, cli, host_only, run, vm_environment, wait_until
from tests.package_support import Workspace, dependency
from tests.span_support import where
from tests.windows_support import kernel32_file_api

# No AGENTICA_PATH roots and no user data folder, so only what a case builds resolves.
HERMETIC = {"AGENTICA_PATH": "", "XDG_DATA_HOME": "/nonexistent-agentica-xdg",
            "LOCALAPPDATA": "/nonexistent-agentica-xdg"}

GIT = "https://github.com/owner/greeter.git"

# A module two levels down: a struct, a constant long enough to be blanked in the stub, one that is not, a multi-line
# one, non-ASCII text, a heredoc, a function with a body and a private function, which the stub leaves out.
DEEP = """import Shapes from "shapes"

SIZE = 7
ORIGIN = Shapes.Point(x: 0, y: 0)
CHOICES = [Shapes.Kind.Round(1.5), Shapes.Kind.Flat]
LABELS = ["alpha", "beta", "gamma", "delta", "épsilon"]
TABLE = {
  "one": 1,
  "two": 2,
}

struct Item
  name: String
  count: Int
end

enum Pick
  One(Item)
  Nothing
end

def make(name: String) -> Item
  total = SIZE * 2
  note = <<~TEXT
    héllo #{name}
    second line
  TEXT
  return Item(name: tidy(name) + note, count: total)
end

private

def tidy(name: String) -> String
  return name.strip
end
"""

MID = """import Deep from "deep"

def build(name: String) -> Deep.Item
  return Deep.make(name)
end

def pick(item: Deep.Item) -> Deep.Pick
  return Deep.Pick.One(item)
end
"""

SHAPES = """struct Point
  x: Int
  y: Int
end

enum Kind
  Round(Float)
  Flat
end
"""

GREET = 'def hello(name: String) -> String\n  return "hello " + name\nend\n'

MAIN = '''import Queue from "std/queue"
import Greet from "pkg/greeter/greet"
import Mid from "mid"
import Deep from "deep"
import Shapes from "shapes"

def main() -> Void
  item = Mid.build("a")
  size: Int = Deep.SIZE
  origin: Shapes.Point = Deep.ORIGIN
  choices: List[Shapes.Kind] = Deep.CHOICES
  start: List[String] = Deep.LABELS
  queue = Queue.from([item.name])
  puts(Greet.hello(item.name))
  puts(size.to_s)
  puts(Queue.size(queue).to_s)
  puts(origin.x.to_s)
  puts(choices.size.to_s)
  puts(start.join(","))
end
'''


def build(base, extra=""):
    """The project of the cases under `base`; `extra` is text for the end of its manifest."""
    workspace = Workspace(base)
    workspace.add_package("greeter", GIT, {"greet.agc": GREET}, tag="v1.0.0")
    workspace.write_manifest({"greeter": dependency(GIT, tag="v1.0.0")}, extra)
    workspace.write_lock()
    for name, text in (("main", MAIN), ("mid", MID), ("deep", DEEP), ("shapes", SHAPES)):
        (workspace.project / (name + ".agc")).write_text(text, encoding="utf-8")
    return workspace


@pytest.fixture
def ws(tmp_path):
    return build(tmp_path)


@pytest.fixture(scope="module")
def warm_template(tmp_path_factory):
    """The project of the cases with its entries written once (the cold, warm and off runs of `settled`), a copy of
    the whole folder to start each case from, and the answers of the project."""
    base = tmp_path_factory.mktemp("check-cache-warm") / "base"
    template = build(base)
    answered = settled(template)
    assert answered[0][0] == 0
    snapshot = base.parent / "snapshot"
    shutil.copytree(base, snapshot, symlinks=True)
    return template, snapshot, answered


@pytest.fixture
def warm(warm_template):
    """The project with its entries in place, as `settled` leaves it, from the same state in every case: the folder
    is put back from the copy at the same path, because the entries hold the keys of their files."""
    template, snapshot, _ = warm_template
    shutil.rmtree(template.base)
    shutil.copytree(snapshot, template.base, symlinks=True)
    return copy.deepcopy(template)


@pytest.fixture(scope="module")
def expected(warm_template):
    """The answers of the `warm` project without the cache (`settled` asked them with --no-cache), which every run with
    the entries in any state must give. Each case puts the folder back at the same path, so they hold for all."""
    return warm_template[2]


def folder_of(ws):
    return getattr(ws, "build", ws.base / "build")


def entries(ws):
    found = folder_of(ws) / "check"
    return sorted(found.glob("*.chk")) if found.is_dir() else []


def environment(ws, **extra):
    return vm_environment({**HERMETIC, **ws.cache_variables, "AGENTICA_BUILD_DIR": str(folder_of(ws)), **extra})


def ask(ws, words, **options):
    return run(cli() + [str(word) for word in words], cwd=ws.project, env=environment(ws), **options)


def answers(ws, *flags, source=MAIN, needle="Mid.build", inside=5):
    """What the three commands print for main.agc, as (code, stdout, stderr) each; `flags` (`--no-cache`) go before
    the command. The type is asked `inside` characters into `needle` in `source`, the text of main.agc."""
    position = "main.agc:%d:%d" % where(source, needle, inside)
    results = []
    for words in (["--json", *flags, "check", "main.agc"], ["--json", *flags, "type-at", position],
                  ["--json", *flags, "outline", "main.agc"]):
        done = ask(ws, words)
        results.append((done.code, done.stdout, done.stderr))
    return results


def settled(ws, *flags, **asked):
    """The answers with the cache cold (first run), warm (second) and off, which must be one; the answers."""
    cold = answers(ws, *flags, **asked)
    warm = answers(ws, *flags, **asked)
    off = answers(ws, "--no-cache", *flags, **asked)
    # The answers whole: pytest's diff cuts long ones, and which run lost what is the clue (#1098).
    assert cold == warm == off, "cold: %r\nwarm: %r\noff: %r" % (cold, warm, off)
    return warm


def edit(ws, name, old, new):
    path = ws.project / (name + ".agc")
    text = path.read_text(encoding="utf-8")
    assert old in text
    path.write_text(text.replace(old, new, 1), encoding="utf-8")


def sealed(raw):
    """The bytes of an entry whose imports or constants were changed, with the digest that says they are whole."""
    text = raw.decode("utf-8")
    head = re.search(r"\nstub (\d+) [0-9a-f]{64} ", text)
    tail = text[head.end() + 65 + int(head.group(1)):]
    digest = hashlib.sha256(tail.encode("utf-8")).hexdigest()
    return (text[:head.end()] + digest + text[head.end() + 64:]).encode("utf-8")


def checked_again(ws):
    """Changes the text of main.agc, so it is checked, and not known to pass as it was."""
    with open(ws.project / "main.agc", "a", encoding="utf-8") as main:
        main.write("\n# checked again\n")


def test_warm_cold_and_off_answer_alike_and_a_hit_skips_the_check(ws):
    first = settled(ws)
    assert first[0] == (0, '{"ok":true}\n', "")
    kept = entries(ws)
    # One entry for each file: main, mid, deep, shapes, the package module and the standard library module.
    assert len(kept) >= 6
    # The stub of a module keeps its exported functions and leaves its private ones out.
    stubs = [path.read_bytes() for path in kept if b"struct Item" in path.read_bytes()]
    assert len(stubs) == 1
    assert b"def make(name: String) -> Item" in stubs[0]
    assert b"tidy" not in stubs[0]
    # A run that finds every entry in place writes nothing.
    stamps = [(path.stat().st_mtime_ns, path.read_bytes()) for path in kept]
    answers(ws)
    assert [(path.stat().st_mtime_ns, path.read_bytes()) for path in entries(ws)] == stamps
    # An entry that lies about the type of `Deep.SIZE` changes what the root gets: only a run that read it can.
    tampered = [path for path in kept if b"\nconst SIZE i" in path.read_bytes()]
    assert len(tampered) == 1
    assert any(b"\nconst ORIGIN T@" in path.read_bytes() for path in kept)
    tampered[0].write_bytes(sealed(tampered[0].read_bytes().replace(b"\nconst SIZE i", b"\nconst SIZE s")))
    # The root passed with this text and is not checked again; with another one it is.
    assert answers(ws)[0][0] == 0
    checked_again(ws)
    assert answers(ws)[0][0] == 1
    assert answers(ws, "--no-cache")[0] == (0, '{"ok":true}\n', "")


EDITS = [
    # Two levels down, in a constant and in a signature the root and the middle module use (an edit of a body is the
    # error cases below).
    ("deep", "SIZE = 7\n", "SIZE = 8\n"),
    ("deep", '"épsilon"', '"epsilon", "zeta"'),
    ("deep", "count: Int\nend", "count: Int\n  extra: Int = 0\nend"),
    # Errors: in the module two levels down, in the middle one, and in the root, each once the entries are there.
    ("deep", "total = SIZE * 2", "total = SIZE * missing"),
    ("mid", "Deep.make(name)", "Deep.make(1)"),
    ("main", "size: Int = Deep.SIZE", "size: String = Deep.SIZE"),
    ("deep", "def make(name: String)", "def make(name: Int)"),
    # A private name of a module is not something the root can import, whether or not the stub has it.
    ("main", 'import Deep from "deep"', 'import {tidy} from "deep"\nimport Deep from "deep"'),
    ("deep", "def tidy(name: String) -> String", "def tidy(name: Int) -> String"),
    ("shapes", "x: Int", "x: Float"),
    ("greeter", 'return "hello " + name', "return 1 + name"),
]


@pytest.mark.parametrize("name,old,new", EDITS, ids=["%s-%d" % (step[0], at) for at, step in enumerate(EDITS)])
def test_an_edit_gives_the_answers_of_a_run_without_the_cache(warm, name, old, new):
    ws = warm
    if name == "greeter":
        # A package is read from deps/ and checked by its hash in the lock: the file is changed in place and the lock
        # follows it, as `agentica install` would leave it.
        path = ws.deps / "greeter" / "greet.agc"
        path.write_text(path.read_text(encoding="utf-8").replace(old, new), encoding="utf-8")
        ws.locked.clear()
        ws.add_package("greeter", GIT, {"greet.agc": path.read_text(encoding="utf-8")}, tag="v1.0.0")
        ws.write_lock()
    else:
        edit(ws, name, old, new)
    assert settled(ws)[0][0] in (0, 1)


def test_a_comment_after_the_end_of_a_function_still_gives_a_stub(ws):
    edit(ws, "mid", "return Deep.make(name)\nend", "return Deep.make(name)\nend # builds")
    edit(ws, "deep", "return name.strip\nend", "return name.strip\nend # private")
    assert settled(ws)[0][0] == 0
    for marker in (b"def pick", b"struct Item"):
        stubbed = [path.read_bytes() for path in entries(ws) if marker in path.read_bytes()]
        assert len(stubbed) == 1
        assert b"\nstub 0 " not in stubbed[0]
        assert b"tidy" not in stubbed[0]


def test_a_one_line_function_stays_whole_in_the_stub_of_its_file(ws):
    edit(ws, "deep", "\ndef make(", "\ndef tidied(name: String) -> String = tidy(name) + LABELS[0]\n\ndef make(")
    path = ws.project / "deep.agc"
    path.write_text(path.read_text(encoding="utf-8") + "\ndef twice(name: String) -> String = <<~TEXT\n"
                    "  #{tidy(name)}\n  end\nTEXT\n\ndef last(name: String) -> String\n  tidy(name)\nend\n", encoding="utf-8")
    assert settled(ws)[0][0] == 0
    entry, = (raw for raw in (path.read_bytes() for path in entries(ws)) if b"struct Item" in raw)
    assert [name in entry for name in (b"= tidy(name) + LABELS[0]\n", b"def twice", b"  #{tidy(name)}\n  end\nTEXT\n",
                                       b"def tidy", b"def last", b"alpha")] == [True] * 3 + [False] * 3
    # Only the root changed, so the others are read from their stubs.
    edit(ws, "main", "\ndef main", "\n# Changed.\ndef main")
    assert settled(ws, source=(ws.project / "main.agc").read_text(encoding="utf-8"))[0][0] == 0


def test_a_one_line_generic_function_keeps_the_private_function_it_pipes_to(ws):
    """Without `key`, `|> key()` would be the derived method of Box, which needs the private field of Secret."""
    project = ws.project
    (project / "low.agc").write_text(
        "@Derive(key)\nstruct Box[T]\n  value: T\nend\n\n"
        "def shown[T](value: T) -> String = Box(value: value) |> key()\n\nprivate\n\n"
        "def key[T](box: Box[T]) -> String\n  \"box #{[box.value].size}\"\nend\n\n"
        "def cut() -> Int\n  1\nend\n", encoding="utf-8")
    (project / "secret.agc").write_text("struct Secret\n  id: Int\n\n  private\n\n  token: String\nend\n\n"
                                        'def make() -> Secret = Secret(id: 1, token: "t")\n', encoding="utf-8")
    main = ('import Low from "low"\nimport Secret from "secret"\n\ndef main() -> Void\n'
            "  puts(Low.shown(Secret.make()))\nend\n")
    for text in (main, main + "\n# Changed.\n"):
        (project / "main.agc").write_text(text, encoding="utf-8")
        assert settled(ws, source=text, needle="Low.shown")[0][0] == 0
    low, = (raw for raw in (path.read_bytes() for path in entries(ws)) if b"struct Box" in raw)
    assert b"def key[T]" in low and b"def cut" not in low


def test_the_style_rule_is_found_in_a_module_that_has_an_entry(tmp_path):
    ws = build(tmp_path, extra="\n[style]\nblank_line_after_end = true\n")
    assert settled(ws)[0] == (0, '{"ok":true}\n', "")
    # A module that follows the rule is marked, and its text is not lexed for the rule again.
    assert any(b"\nstyle 1\n" in path.read_bytes() for path in entries(ws))
    broken = "  if SIZE > 100\n    puts(\"big\")\n  end\n  total = SIZE * 2"
    edit(ws, "deep", "  total = SIZE * 2", broken)
    refused = settled(ws)
    assert refused[0][0] == 1
    problem = json.loads(refused[0][2])
    assert (problem["code"], problem["file"].endswith("deep.agc")) == ("CHECK-BLANK-LINE-AFTER-END", True)
    # The entry of the broken text says it is not marked. One that said so would be taken for true, which shows that
    # a marked module is not looked at: only a run that read the entry gives a different answer.
    flagged = []
    for path in entries(ws):
        raw = path.read_bytes()
        if b"\nstyle 0\n" in raw and b"struct Item" in raw:
            flagged.append(path)
    assert len(flagged) == 1
    flagged[0].write_bytes(flagged[0].read_bytes().replace(b"\nstyle 0\n", b"\nstyle 1\n", 1))
    assert answers(ws)[0][0] == 0
    assert answers(ws, "--no-cache")[0][0] == 1
    edit(ws, "deep", "  end\n  total", "  end\n\n  total")
    assert settled(ws)[0][0] == 0


def test_a_query_forgives_an_unused_import_of_the_root_only_and_check_still_refuses_both(ws):
    project = ws.project
    (project / "lib.agc").write_text('import Shapes from "shapes"\n\ndef one() -> Int\n  return 1\nend\n',
                                     encoding="utf-8")
    (project / "main.agc").write_text('import Lib from "lib"\n\ndef main() -> Void\n  puts(Lib.one())\nend\n',
                                      encoding="utf-8")

    def asked(command, argument):
        done = ask(ws, ["--json", command, argument])
        problem = json.loads(done.stderr) if done.code else None
        return done.code, (problem["code"], problem["file"].endswith("lib.agc")) if problem else None

    # An imported file keeps the rule in a query, and `check` after a query says the same.
    refused = (1, ("CHECK-UNUSED-IMPORT", True))
    assert [asked("type-at", "main.agc:4:8"), asked("check", "main.agc")] == [refused] * 2

    # The file a query is asked about is forgiven, and `check` still refuses it after the query.
    (project / "main.agc").write_text('import Shapes from "shapes"\n\ndef main() -> Void\n  puts(1)\nend\n',
                                      encoding="utf-8")
    assert asked("type-at", "main.agc:4:8")[0] == 0
    assert asked("check", "main.agc") == (1, ("CHECK-UNUSED-IMPORT", False))

    # A file that a query forgave as its root is still refused when another file imports it, after that query.
    (project / "main.agc").write_text('import Lib from "lib"\n\ndef main() -> Void\n  puts(Lib.one())\nend\n',
                                      encoding="utf-8")
    assert asked("type-at", "lib.agc:4:10")[0] == 0
    assert asked("check", "main.agc") == refused


def test_a_package_changed_behind_its_lock_is_refused_with_entries_in_place(warm):
    ws = warm
    path = ws.deps / "greeter" / "greet.agc"
    path.write_text(path.read_text(encoding="utf-8").replace("hello ", "bye "), encoding="utf-8")
    refused = settled(ws)
    assert refused[0][0] == 1
    assert json.loads(refused[0][2])["code"] == "PKG-HASH-MISMATCH"


def test_the_entries_of_a_clean_tree_serve_a_second_root_and_an_edited_buffer(warm):
    ws = warm
    # The LSP form: the root is the text on stdin, the imports are the files, which the cache serves.
    buffer = MAIN.replace("puts(size.to_s)", "puts(size + 1.5)")
    answers_cached = ask(ws, ["--json", "check", "--stdin", "main.agc"], stdin=buffer)
    answers_off = ask(ws, ["--json", "--no-cache", "check", "--stdin", "main.agc"], stdin=buffer)
    assert (answers_cached.code, answers_cached.stdout, answers_cached.stderr) == (
        answers_off.code, answers_off.stdout, answers_off.stderr)
    assert answers_cached.code == 1


def change_digit(found):
    """The match of the stub line with the first hex digit of its digest changed."""
    return found.group(1) + (b"1" if found.group(2) == b"0" else b"0")


def corrupt_cases():
    """Entries that are not what a run wrote, each as a function from the good bytes."""
    return {
        "garbage": lambda good: bytes(range(256)) * 4,
        "truncated": lambda good: good[:len(good) // 2],
        "other version": lambda good: good.replace(b"version ", b"version x", 1),
        "stub size negative": lambda good: good.replace(b"\nstub ", b"\nstub -", 1),
        "stub size not a number": lambda good: good.replace(b"\nstub ", b"\nstub x", 1),
        "stub digest wrong": lambda good: re.sub(rb"(\nstub \d+ )([0-9a-f])", change_digit, good, count=1),
        "stub digest missing": lambda good: re.sub(rb"(\nstub \d+) [0-9a-f]{64}", rb"\1", good, count=1),
        "constant line wrong": lambda good: sealed(good + b"\nconst"),
        "tail digest wrong": lambda good: good + b"\nimport mid.agc",
        "constant type wrong": lambda good: sealed(good.replace(b"\nconst SIZE i", b"\nconst SIZE T9:no", 1)),
        "constant type deep": lambda good: sealed(good.replace(b"\nconst SIZE i", b"\nconst SIZE " + b"L" * 500 + b"i", 1)),
        "style flag wrong": lambda good: re.sub(rb"\nstyle [01]\n", b"\nstyle 2\n", good, count=1),
    }


@pytest.mark.parametrize("case", sorted(corrupt_cases()), ids=str)
def test_a_corrupt_entry_is_a_miss_and_never_a_different_answer(warm, expected, case):
    ws = warm
    assert entries(ws)
    for path in entries(ws):
        good = path.read_bytes()
        path.write_bytes(corrupt_cases()[case](good))
    assert answers(ws) == expected
    if case == "garbage":
        # The run wrote the entries again: they answer the same.
        assert answers(ws) == expected


def test_a_misaligned_stub_is_a_miss(warm, expected):
    ws = warm
    for path in entries(ws):
        good = path.read_bytes()
        # The stub is replaced by text of the same length that declares something else.
        path.write_bytes(good.replace(b"struct Item", b"struct Itex", 1))
    assert answers(ws) == expected


def test_no_cache_writes_nothing_and_leaves_what_is_there(ws):
    answers(ws, "--no-cache")
    assert not folder_of(ws).exists()
    settled(ws)
    kept = {path: path.read_bytes() for path in entries(ws)}
    answers(ws, "--no-cache")
    assert {path: path.read_bytes() for path in entries(ws)} == kept


@host_only(not POSIX_PYTHON, "file modes and links")
def test_a_folder_or_entry_that_is_not_private_is_not_used(warm, expected):
    ws = warm
    kept = {path: path.read_bytes() for path in entries(ws)}
    victim = entries(ws)[0]
    # An entry other users can write.
    victim.chmod(0o666)
    assert answers(ws) == expected
    victim.chmod(0o600)
    # An entry that is a link to a good entry of another file.
    other = entries(ws)[1]
    victim.unlink()
    victim.symlink_to(other)
    assert answers(ws) == expected
    victim.unlink()
    victim.write_bytes(kept[victim])
    # The folder other users can write: nothing is read from it and nothing is written to it.
    folder = folder_of(ws) / "check"
    folder.chmod(0o777)
    before = {path.name: path.read_bytes() for path in folder.iterdir()}
    edit(ws, "deep", "total = SIZE * 2", "total = SIZE * 5")
    assert answers(ws) == answers(ws, "--no-cache")
    assert {path.name: path.read_bytes() for path in folder.iterdir()} == before
    folder.chmod(stat.S_IRWXU)
    # The folder itself a link.
    moved = folder_of(ws) / "elsewhere"
    folder.rename(moved)
    folder.symlink_to(moved)
    assert answers(ws) == answers(ws, "--no-cache")
    assert os.path.islink(folder)


def stamps(ws):
    return {path.name: (path.stat().st_mtime_ns, path.read_bytes()) for path in entries(ws)}


def test_a_path_with_a_space_still_hits(tmp_path):
    # The type of a struct or enum constant holds the key of its file, which has the spaces of the path.
    spaced = build(tmp_path / "my project")
    expected = settled(spaced)
    assert expected[0] == (0, '{"ok":true}\n', "")
    assert any(b"\nconst ORIGIN T@" in path.read_bytes() and b" project" in path.read_bytes() for path in entries(spaced))
    kept = stamps(spaced)
    assert answers(spaced) == expected
    assert stamps(spaced) == kept


def test_a_program_without_imports_makes_no_build_folder(tmp_path):
    (tmp_path / "hello.agc").write_text('def main() -> Void\n  puts("hi")\nend\n', encoding="utf-8")
    env = vm_environment({"AGENTICA_BUILD_DIR": None})
    for words in (["check", "hello.agc"], ["type-at", "hello.agc:2:3"]):
        done = run(cli() + ["--json", *words], cwd=tmp_path, env=env)
        assert done.code == 0, done.stderr
    assert not (tmp_path / "_build").exists()


def test_two_projects_with_one_build_folder_keep_their_own_entries(tmp_path):
    shared = tmp_path / "shared"
    first = build(tmp_path / "one")
    second = build(tmp_path / "two", extra="\n[style]\nmax_line_width = 100\n")
    first.build = second.build = shared
    expected = (settled(first), settled(second))
    # Both import std/queue: with one name for its entry they would replace each other on every run.
    kept = stamps(first)
    assert answers(first) == expected[0]
    assert answers(second) == expected[1]
    assert stamps(first) == kept


def test_runs_at_the_same_time_give_one_answer_and_leave_valid_entries(ws):
    expected = answers(ws, "--no-cache")
    with ThreadPoolExecutor(max_workers=6) as pool:
        together = list(pool.map(lambda _: answers(ws), range(6)))
    assert together == [expected] * 6
    # On Windows a scanner can hold a temporary file for a moment, so that its removal has to be tried again, or (on a
    # file system without POSIX delete) keep the name of a removed one.
    assert wait_until(lambda: not list((folder_of(ws) / "check").glob("*tmp*")), 5)
    # Every entry is valid: another run finds all of them and writes nothing.
    kept = stamps(ws)
    assert answers(ws) == expected
    assert stamps(ws) == kept


def test_a_write_that_cannot_rename_into_place_leaves_no_temporary_file(ws):
    expected = settled(ws)
    taken = entries(ws)
    assert taken
    # A folder in the place of each entry: the read is a miss, the old entry is not removed and the rename fails, as it
    # does for a run that finds the entry another run just made.
    for path in taken:
        path.unlink()
        path.mkdir()
    assert answers(ws) == expected
    assert all(path.is_dir() for path in taken)
    assert not list((folder_of(ws) / "check").glob("*tmp*"))


@host_only(os.name != "nt", "only Windows locks a folder against a rename")
def test_a_write_tries_again_while_a_handle_stops_the_rename(ws):
    settled(ws)
    folder = folder_of(ws) / "check"
    before, kept = entries(ws), stamps(ws)
    kernel32 = kernel32_file_api()
    # What a Path.remove of Agentica 0.50 holds: FILE_TRAVERSE on the folder, sharing reads only.
    handle = kernel32.CreateFileW(str(folder), 0x20, 1, None, 3, 0x02000000, None)
    assert handle != ctypes.c_void_p(-1).value
    checked_again(ws)
    with ThreadPoolExecutor(max_workers=1) as pool:
        check = pool.submit(ask, ws, ["check", "main.agc"])
        try:
            # The rename follows the temporary file at once; the handle closes while it is being tried again.
            assert wait_until(lambda: check.done() or any(folder.glob("*tmp*")), interval=0.001)
            time.sleep(0.02)
        finally:
            kernel32.CloseHandle(handle)
        assert check.result().code == 0
    # The entry of main.agc was written again, and none is missing.
    assert entries(ws) == before
    assert stamps(ws) != kept


# A facade that passes on a function, a type and a constant of deep.agc (`export Alias.name`), and a root that uses them
# through it.
FACADE = '''import Deep from "deep"

export Deep.make
export Deep.Item
export Deep.SIZE
'''

THROUGH_FACADE = '''import Facade from "facade"
import Deep from "deep"

def main() -> Void
  item: Deep.Item = Facade.make("a")
  size: Int = Facade.SIZE
  puts(item.name)
  puts(size.to_s)
end
'''


def test_a_module_that_re_exports_answers_alike_cold_warm_and_off_and_after_edits(ws):
    (ws.project / "facade.agc").write_text(FACADE, encoding="utf-8")
    (ws.project / "main.agc").write_text(THROUGH_FACADE, encoding="utf-8")
    asked = {"source": THROUGH_FACADE, "needle": "Facade.make", "inside": 8}
    first = settled(ws, **asked)
    assert first[0] == (0, '{"ok":true}\n', "")
    # The type of the name through the facade is the one of the original declaration.
    assert json.loads(first[1][1])["definition"]["file"].endswith("deep.agc")
    # An entry exists for the facade, and an edit of the original reaches the root through it.
    assert len(entries(ws)) >= 3
    edit(ws, "deep", "SIZE = 7\n", "SIZE = 8\n")
    assert settled(ws, **asked)[0][0] == 0
    edit(ws, "deep", "def make(name: String)", "def make(name: Int)")
    assert settled(ws, **asked)[0][0] == 1
    edit(ws, "facade", "export Deep.SIZE", "export Deep.SIZES")
    assert settled(ws, **asked)[0][0] == 1


# A module whose struct field and function use an `ATS` table type, which the stub of the module must carry.
TABLES = """struct Shared
  hits: ATS[String, Int]
end

def fresh() -> Shared
  hits: ATS[String, Int] = ATS.new()
  return Shared(hits: hits)
end
"""

THROUGH_TABLES = '''import Tables from "tables"

def main() -> Void
  shared = Tables.fresh()
  count = shared.hits.add("home", 1)
  puts(count.to_s)
end
'''


def test_a_table_type_in_a_module_answers_alike_cold_warm_and_off(ws):
    (ws.project / "tables.agc").write_text(TABLES, encoding="utf-8")
    (ws.project / "main.agc").write_text(THROUGH_TABLES, encoding="utf-8")
    # The type is asked inside `hits` of `shared.hits`.
    asked = {"source": THROUGH_TABLES, "needle": "d.hits"}
    first = settled(ws, **asked)
    assert first[0] == (0, '{"ok":true}\n', "")
    assert json.loads(first[1][1])["type"] == "ATS[String, Int]"
    edit(ws, "tables", "hits: ATS[String, Int]\nend", "hits: ATS[String, Float]\nend")
    assert settled(ws, **asked)[0][0] == 1


# A module with a function whose block ends with an `if`, which gives the block its type.
LAST_IF = """def pick(n: Int) -> Task[Int]
  Task.spawn do
    if n > 1
      n
    else
      0
    end
  end
end
"""

THROUGH_LAST_IF = '''import Work from "work"

def main() -> Void
  sizes = (1..2).map do |n|
    if n > 1
      Task.await(Work.pick(n))
    else
      0
    end
  end
  puts(sizes)
end
'''


def test_an_if_that_gives_the_value_of_its_block_answers_alike_cold_warm_and_off(ws):
    (ws.project / "work.agc").write_text(LAST_IF, encoding="utf-8")
    (ws.project / "main.agc").write_text(THROUGH_LAST_IF, encoding="utf-8")
    asked = {"source": THROUGH_LAST_IF, "needle": "sizes)", "inside": 1}
    first = settled(ws, **asked)
    assert first[0] == (0, '{"ok":true}\n', "")
    assert json.loads(first[1][1])["type"] == "List[Int]"
    edit(ws, "work", "      0\n", "      puts(0)\n")
    failed = settled(ws, **asked)[0]
    assert (failed[0], json.loads(failed[2])["code"]) == (1, "CHECK-TYPE-MISMATCH")


# A module whose constants have the type of a generic struct with arguments and an Optional, which the entry writes
# with their own letters.
GENERIC = """ORIGIN = Pt(x: ["a"])
LIMIT = some(3)

struct Pt[T]
  x: T
end
"""

THROUGH_GENERIC = '''import Gen from "gen"

def main() -> Void
  origin: Gen.Pt[List[String]] = Gen.ORIGIN
  limit: Optional[Int] = Gen.LIMIT
  puts("#{origin.x.size} #{limit}")
end
'''


def test_a_generic_struct_constant_is_read_back_from_its_entry(ws):
    (ws.project / "gen.agc").write_text(GENERIC, encoding="utf-8")
    (ws.project / "main.agc").write_text(THROUGH_GENERIC, encoding="utf-8")
    asked = {"source": THROUGH_GENERIC, "needle": "origin.x"}
    first = settled(ws, **asked)
    assert first[0] == (0, '{"ok":true}\n', "")
    assert any(b"\nconst ORIGIN G@" in path.read_bytes() for path in entries(ws))
    assert any(b"\nconst LIMIT Pi" in path.read_bytes() for path in entries(ws))
    # The second run reads the entry: the same wrong use gets the same diagnostic, cold, warm and off.
    for right, mistake in [("Gen.Pt[List[String]]", "Gen.Pt[Int]"), ("Optional[Int]", "Optional[String]")]:
        wrong = THROUGH_GENERIC.replace(right, mistake)
        (ws.project / "main.agc").write_text(wrong, encoding="utf-8")
        failed = settled(ws, source=wrong, needle="origin.x")
        assert failed[0][0] == 1
        assert json.loads(failed[0][2])["code"] == "CHECK-TYPE-MISMATCH"


# A constant whose type is a struct of a module block of its own file.
BLOCKED = """ORIGIN = Geo.Point(x: 0, y: 0)

module Geo
  struct Point
    x: Int
    y: Int
  end

  struct Size
    x: String
  end
end
"""

THROUGH_BLOCKED = '''import Gen from "gen"

def main() -> Void
  n: Int = Gen.ORIGIN.x
  puts(n.to_s)
end
'''


def test_a_constant_with_the_type_of_a_module_block_is_read_back_from_its_entry(ws):
    (ws.project / "gen.agc").write_text(BLOCKED, encoding="utf-8")
    (ws.project / "main.agc").write_text(THROUGH_BLOCKED, encoding="utf-8")
    asked = {"source": THROUGH_BLOCKED, "needle": "ORIGIN.x"}
    assert settled(ws, **asked)[0] == (0, '{"ok":true}\n', "")
    # Only a run that takes the file as clean reads the type of ORIGIN from its entry, which names a struct of the
    # block: the block is known when the file is vouched for.
    tampered = [path for path in entries(ws) if b"#Geo5:Point" in path.read_bytes()]
    assert len(tampered) == 1
    tampered[0].write_bytes(sealed(tampered[0].read_bytes().replace(b"#Geo5:Point", b"#Geo4:Size")))
    checked_again(ws)
    assert json.loads(answers(ws, **asked)[0][2])["code"] == "CHECK-TYPE-MISMATCH"


# A module with a generic function: the stub keeps the signature with its type parameters, and the body goes.
GENERIC_FUNCTION = """def first_or[T](xs: List[T], fallback: T) -> T
  if xs.length == 0
    return fallback
  end

  return xs[0]
end
"""

THROUGH_GENERIC_FUNCTION = '''import Gen from "gen"

def main() -> Void
  n: Int = Gen.first_or([], 3)
  puts(n.to_s)
end
'''


def test_a_generic_function_is_called_through_its_stub(ws):
    (ws.project / "gen.agc").write_text(GENERIC_FUNCTION, encoding="utf-8")
    (ws.project / "main.agc").write_text(THROUGH_GENERIC_FUNCTION, encoding="utf-8")
    asked = {"source": THROUGH_GENERIC_FUNCTION, "needle": "Gen.first_or"}
    assert settled(ws, **asked)[0] == (0, '{"ok":true}\n', "")
    stubs = [path.read_bytes() for path in entries(ws) if b"def first_or" in path.read_bytes()]
    assert len(stubs) == 1 and b"def first_or[T](xs: List[T], fallback: T) -> T" in stubs[0]
    # The second run reads the entry: the same wrong use gets the same diagnostic, cold, warm and off.
    wrong = THROUGH_GENERIC_FUNCTION.replace("n: Int", "n: String")
    (ws.project / "main.agc").write_text(wrong, encoding="utf-8")
    failed = settled(ws, source=wrong, needle="Gen.first_or")
    assert failed[0][0] == 1
    assert json.loads(failed[0][2])["code"] == "CHECK-TYPE-MISMATCH"


# Generic functions whose body calls JSON.encode, or reaches it through another generic function (of the same module, or
# of base.agc through a private one), or also waits for a constant that the stub blanks: their JSON needs come from their
# bodies, which a stub must keep (#2277).
ENCODES = {
    "direct": "def enc[T](value: T) -> String\n  text = JSON.encode(value)\n  text\nend\n",
    "inherited": ("def enc[T](value: T) -> String\n  text = wrap(value)\n  text\nend\n\n"
                  "def wrap[T](value: T) -> String\n  text = JSON.encode(value)\n  text\nend\n"),
    "modules": ('import Base from "base"\n\n'
                "def enc[T](value: T) -> String\n  text = Base.pack(value)\n  text\nend\n"),
    "waits": ("RETRY_MS = 24 * 60 * 60 * 1000 + 500\n\n"
              "def enc[T](value: T) -> String\n  Task.sleep(RETRY_MS)\n  text = JSON.encode(value)\n  text\nend\n"),
}
OTHER = "\ndef other(x: Int) -> Int\n  y = x + 1\n  y\nend\n"
BASE = (OTHER.lstrip() + "\ndef pack[T](value: T) -> String\n  text = wrap(value)\n  text\nend\n\nprivate\n\n"
        "def wrap[T](value: T) -> String\n  text = JSON.encode(value)\n  text\nend\n")

CONN = """struct Conn
  id: Int

  private

  secret: String
end

def open() -> Conn = Conn(id: 1, secret: "s")
"""


@pytest.mark.parametrize("body", sorted(ENCODES))
def test_a_generic_function_keeps_its_json_needs_in_its_stub(ws, body):
    (ws.project / "lib.agc").write_text(ENCODES[body] + OTHER, encoding="utf-8")
    (ws.project / "base.agc").write_text(BASE, encoding="utf-8")
    (ws.project / "conn.agc").write_text(CONN, encoding="utf-8")
    main = ws.project / "encode_main.agc"
    text = 'import L from "lib"\nimport C from "conn"\n\ndef main() -> Void\n  puts(L.enc(C.open()%s))\nend\n'
    main.write_text(text % ".id", encoding="utf-8")
    assert alike_cold_and_warm(ws, main) == 0
    stubs = [path.read_bytes() for path in entries(ws) if b"def other" in path.read_bytes()]
    assert len(stubs) == (2 if body == "modules" else 1)
    assert all(b"y = x + 1" not in stub and b"  text = " in stub and b"60 * 60" not in stub for stub in stubs)
    main.write_text(text % "", encoding="utf-8")
    assert alike_cold_and_warm(ws, main) == 1
    done = ask(ws, ["--json", "check", main])
    assert json.loads(done.stderr)["code"] == "CHECK-PRIVATE-FIELD"


# A module with constants a default may name (a short one and a long string, which the stub keeps, being one literal)
# and one that no default may (a long list, which the stub blanks).
LIMITS = """SMALL = 7
LONG_TEXT = "a text long enough to be blanked in the stub"
LONG_LIST = [1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12]
"""

THROUGH_LIMITS = '''import Lim from "lim"

def show(a: Int = Lim.SMALL, b: String = Lim.LONG_TEXT) -> String
  return "#{a} #{b}"
end

def main() -> Void
  puts(show())
end
'''


def refused_long_list_default(ws):
    """Cold, warm and off, a default that names `Lim.LONG_LIST` for a `List[Int]` is CHECK-DEFAULT-VALUE."""
    wrong = THROUGH_LIMITS.replace("b: String = Lim.LONG_TEXT", "b: List[Int] = Lim.LONG_LIST")
    wrong = wrong.replace('"#{a} #{b}"', '"#{a} #{b.size}"')
    (ws.project / "main.agc").write_text(wrong, encoding="utf-8")
    failed = settled(ws, source=wrong, needle="Lim.SMALL")
    assert failed[0][0] == 1
    assert json.loads(failed[0][2])["code"] == "CHECK-DEFAULT-VALUE"


def test_a_default_that_names_a_constant_of_a_stubbed_module_answers_alike(ws):
    (ws.project / "lim.agc").write_text(LIMITS, encoding="utf-8")
    (ws.project / "main.agc").write_text(THROUGH_LIMITS, encoding="utf-8")
    asked = {"source": THROUGH_LIMITS, "needle": "Lim.SMALL"}
    assert settled(ws, **asked)[0] == (0, '{"ok":true}\n', "")
    # The stub keeps the value of LONG_TEXT, which the default reads, so a warm check uses the entry of lim.agc and does
    # not check the whole text again (issue 2071): an entry that lies about the type of SMALL changes the answer.
    entry = next(path for path in entries(ws) if b"\nconst SMALL i" in path.read_bytes())
    kept = entry.read_bytes()
    assert b'"a text long enough to be blanked in the stub"' in kept
    entry.write_bytes(sealed(kept.replace(b"\nconst SMALL i", b"\nconst SMALL s")))
    checked_again(ws)
    assert ask(ws, ["--json", "check", "main.agc"]).code == 1
    entry.write_bytes(kept)
    # The entry of lim.agc holds a stub without the value of the long list, so the answer for the long list must
    # still be the one of the whole text.
    refused_long_list_default(ws)


# Long values of the other kinds a default may name: the stub keeps them too.
KEPT = """NEGATIVE = -1_000_000_000_000_000_000
LONG_BYTES = "bytes long enough to stay in the stub".bytes
"""

THROUGH_KEPT = '''import Lim from "lim"

def show(a: Int = Lim.NEGATIVE, b: Bytes = Lim.LONG_BYTES) -> String
  return "#{a} #{b.size}"
end

def main() -> Void
  puts(show())
end
'''


def test_a_default_that_names_a_long_negative_or_bytes_constant_uses_the_entry(ws):
    (ws.project / "lim.agc").write_text(KEPT, encoding="utf-8")
    (ws.project / "main.agc").write_text(THROUGH_KEPT, encoding="utf-8")
    assert settled(ws, source=THROUGH_KEPT, needle="Lim.NEGATIVE")[0] == (0, '{"ok":true}\n', "")
    entry = next(path for path in entries(ws) if b"\nconst NEGATIVE i" in path.read_bytes())
    kept = entry.read_bytes()
    entry.write_bytes(sealed(kept.replace(b"\nconst NEGATIVE i", b"\nconst NEGATIVE s")))
    checked_again(ws)
    assert ask(ws, ["--json", "check", "main.agc"]).code == 1


# A long list that starts with a 0: the stub puts its own 0 where the whole text has a 0 too, so a look at the text at
# the value cannot tell them apart.
LIMITS_WITH_ZERO = """SMALL = 7
LONG_LIST = [0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12]
"""


def test_a_default_that_names_a_long_list_that_starts_with_zero_answers_alike(ws):
    (ws.project / "lim.agc").write_text(LIMITS_WITH_ZERO, encoding="utf-8")
    (ws.project / "main.agc").write_text(THROUGH_LIMITS, encoding="utf-8")
    refused_long_list_default(ws)


# A value of exactly ELIDE_FROM (24) characters whose first line is a lone `[`: the stub has no room for its 0 beside the
# `(` on that line, so the 0 is on the second. The file ends without a line break after the value.
LONE_BRACKET_VALUE = "[\n1,2,3,4,5,6,7,8,9,10 ]"
LIMITS_LONE_BRACKET = (LIMITS.rsplit("LONG_LIST", 1)[0] + "LONG_LIST = " + LONE_BRACKET_VALUE)


def test_a_default_that_names_a_value_with_a_lone_bracket_line_answers_alike(ws):
    assert len(LONE_BRACKET_VALUE) == 24
    (ws.project / "lim.agc").write_text(LIMITS_LONE_BRACKET, encoding="utf-8")
    (ws.project / "main.agc").write_text(THROUGH_LIMITS, encoding="utf-8")
    # The first run writes the entry of lim.agc; the refused default is then read against its stub.
    assert settled(ws, source=THROUGH_LIMITS, needle="Lim.SMALL")[0] == (0, '{"ok":true}\n', "")
    refused_long_list_default(ws)


def test_a_real_zero_far_after_its_equals_sign_is_no_blanked_value(ws):
    # Blanks between the `=` and the value must not be read as the room a stub leaves for its 0.
    (ws.project / "lim.agc").write_text(LIMITS + "ZERO =" + " " * 30 + "0\n", encoding="utf-8")
    (ws.project / "main.agc").write_text(THROUGH_LIMITS, encoding="utf-8")
    assert settled(ws, source=THROUGH_LIMITS, needle="Lim.SMALL")[0] == (0, '{"ok":true}\n', "")
    zero = THROUGH_LIMITS.replace("a: Int = Lim.SMALL", "a: Int = Lim.ZERO")
    (ws.project / "main.agc").write_text(zero, encoding="utf-8")
    assert settled(ws, source=zero, needle="Lim.ZERO")[0] == (0, '{"ok":true}\n', "")


WAITS = """SHORT = 5
A_RATHER_LONG_DEFAULT_TIMEOUT = 5
NO_WAIT = -A_RATHER_LONG_DEFAULT_TIMEOUT
"""

RECEIVE = '''import Lim from "lim"

def main() -> Void
  ch: Channel[Int] = Channel.new(1)
  puts(ch.recv(Lim.SHORT))
end
'''


def test_a_duration_that_names_a_long_constant_of_a_stubbed_module_answers_alike(ws):
    # The stub of lim.agc blanks the value of NO_WAIT, so the negative timeout must still come from the whole text.
    (ws.project / "lim.agc").write_text(WAITS, encoding="utf-8")
    (ws.project / "main.agc").write_text(RECEIVE, encoding="utf-8")
    assert settled(ws, source=RECEIVE, needle="Lim.SHORT")[0] == (0, '{"ok":true}\n', "")
    wrong = RECEIVE.replace("Lim.SHORT", "Lim.NO_WAIT")
    (ws.project / "main.agc").write_text(wrong, encoding="utf-8")
    failed = settled(ws, source=wrong, needle="Lim.NO_WAIT")
    assert failed[0][0] == 1
    assert json.loads(failed[0][2])["code"] == "CHECK-INVALID-DURATION"


def alike_cold_and_warm(ws, main):
    """The exit code of `check` of `main`, after asserting that a run without the cache and two with it agree."""
    cold, warm, again = (ask(ws, ["--json", *flags, "check", main]) for flags in (["--no-cache"], [], []))
    assert (cold.code, cold.stdout, cold.stderr) == (warm.code, warm.stdout, warm.stderr), main.read_text()
    assert (warm.code, warm.stdout, warm.stderr) == (again.code, again.stdout, again.stderr), main.read_text()
    return cold.code


ROWS = ("struct Row\n  name: String\n  size: Int\nend\n\n"
        "def cells(row: Row) -> List[String]\n  out: List[String] = []\n  comptime for field in Row.members\n"
        "    out = out.push(\"#{field.name}=#{row[field]}\")\n  end\n\n  out\nend\n")


def test_a_module_with_a_comptime_loop_answers_alike_cold_and_warm_across_edits(ws):
    """The copies of a comptime loop take ids after the program's; an entry of the module must not change them."""
    main = ws.project / "rows_main.agc"
    steps = [
        ('puts(Rows.cells(Rows.Row(name: "a", size: 1)))', ROWS),
        ('puts(Rows.cells(Rows.Row(name: "b", size: 2)))', ROWS),
        ('puts(Rows.cells(Rows.Row(name: "b", size: 2)))', ROWS.replace("#{row[field]}", "#{row[field] + 1}")),
        ('puts(Rows.cells(Rows.Row(name: "c", size: 2)))', ROWS),
    ]
    codes = []
    for line, rows in steps:
        (ws.project / "rows.agc").write_text(rows, encoding="utf-8")
        main.write_text('import Rows from "rows"\n\ndef main() -> Void\n  %s\nend\n' % line, encoding="utf-8")
        codes.append(alike_cold_and_warm(ws, main))
    assert codes == [0, 0, 1, 0]
    assert entries(ws)


TEMPLATE = ("def cells[T](value: T) -> List[String]\n  out: List[String] = []\n  comptime for field in T.members\n"
            "    out = out.push(\"#{field.name}=#{value[field]}\")\n  end\n\n  out\nend\n\n"
            "def plain(n: Int) -> Int\n  return n + 1\nend\n")


HELPED = ("def cells[T](value: T) -> List[String]\n  out: List[String] = []\n  comptime for field in T.members\n"
          "    out = out.push(fmt(\"#{field.name}=#{value[field]}\"))\n  end\n\n  out\nend\n\n"
          "def plain(n: Int) -> Int\n  return n + 1\nend\n\nprivate\n\n"
          "def fmt(text: String) -> String = \"<\" + inner(text) + \">\"\n\n"
          "def inner(text: String) -> String = text\n")


def test_a_template_keeps_the_private_functions_it_calls_in_the_stub(ws):
    """The stub of a module keeps a template and the private functions it names, so a warm check stays warm."""
    main = ws.project / "helped_main.agc"
    (ws.project / "helped.agc").write_text(HELPED, encoding="utf-8")
    codes = []
    for name in ("a", "b"):
        main.write_text('import H from "helped"\n\nstruct Mine\n  %s: Int\nend\n\n'
                        "def main() -> Void\n  puts(H.cells(Mine(%s: 2)))\nend\n" % (name, name), encoding="utf-8")
        codes.append(alike_cold_and_warm(ws, main))
    assert codes == [0, 0]
    stubs = [path.read_bytes() for path in entries(ws) if b"def cells" in path.read_bytes()]
    assert len(stubs) == 1 and b"def fmt" in stubs[0] and b"def inner" in stubs[0]
    assert b"return n + 1" not in stubs[0]


# A module whose struct derives a private derivation of the same file.
COUNTED = """@Derive(field_count)
struct Shape
  w: Int
end

def counted(shape: Shape) -> Int
  return shape.field_count + 1
end

private

@Derivation(field_count)
def field_count[T](value: T) -> Int
  return 1
end
"""


def test_a_private_derivation_stays_in_the_stub(ws):
    """A private function with `@Derivation` stays in the stub with its attribute: a clean module's struct derives."""
    main = ws.project / "counted_main.agc"
    (ws.project / "counted.agc").write_text(COUNTED, encoding="utf-8")
    codes = []
    for value in (1, 2):
        main.write_text('import C from "counted"\n\n'
                        "def main() -> Void\n  puts(C.counted(C.Shape(w: %d)))\nend\n" % value, encoding="utf-8")
        codes.append(alike_cold_and_warm(ws, main))
    assert codes == [0, 0]
    stubs = [path.read_bytes() for path in entries(ws) if b"struct Shape" in path.read_bytes()]
    assert len(stubs) == 1 and b"@Derivation(field_count)\ndef field_count" in stubs[0]
    assert b"return shape" not in stubs[0]


# A module that declares a public derivation, with a value method and a method of the type, and a private one.
LABELS = """@Derivation(labeled)
def label[T](value: T) -> String
  parts: List[String] = []
  comptime for field in T.members
    parts = parts.push("#{field.name}=#{value[field]}")
  end

  parts.join(" ")
end

@Derivation(labeled)
def label_size[T]() -> Int
  return 1
end

private

@Derivation(hidden)
def hide[T](value: T) -> String
  return "h"
end
"""


def test_a_derivation_of_a_stubbed_module_serves_the_struct_of_its_importer(ws):
    """`@Derive(L.labeled)` reads the group from the stub of labels.agc, and the private group stays refused."""
    main = ws.project / "labeled_main.agc"
    (ws.project / "labels.agc").write_text(LABELS, encoding="utf-8")
    codes = []
    for group, value in (("labeled", 1), ("labeled", 2), ("hidden", 3), ("labels", 4)):
        main.write_text('import L from "labels"\n\n@Derive(L.%s)\nstruct Pen\n  size: Int\nend\n\n'
                        "def main() -> Void\n  puts(Pen(size: %d).label + Pen.label_size.to_s)\nend\n"
                        % (group, value), encoding="utf-8")
        codes.append(alike_cold_and_warm(ws, main))
    assert codes == [0, 0, 1, 1]
    stubs = [path.read_bytes() for path in entries(ws) if b"def label_size" in path.read_bytes()]
    assert len(stubs) == 1 and b"@Derivation(hidden)\ndef hide" in stubs[0]



def test_a_derivation_made_private_in_a_stubbed_module_is_refused_warm_and_cold(ws):
    """Only labels.agc changes: `labeled` moves below `private`, and the importer's @Derive(L.labeled) is refused."""
    main = ws.project / "labeled_main.agc"
    labels = ws.project / "labels.agc"
    labels.write_text(LABELS, encoding="utf-8")
    main.write_text('import L from "labels"\n\n@Derive(L.labeled)\nstruct Pen\n  size: Int\nend\n\n'
                    "def main() -> Void\n  puts(Pen(size: 1).label)\nend\n", encoding="utf-8")
    assert alike_cold_and_warm(ws, main) == 0
    labels.write_text("def kept() -> Int = 1\n\nprivate\n\n" + LABELS.replace("private\n\n", ""), encoding="utf-8")
    assert alike_cold_and_warm(ws, main) == 1
    found = json.loads(ask(ws, ["--json", "check", main]).stderr)
    assert found["code"] == "CHECK-IMPORT-NAME"


def heavy_loops(name, prefix):
    """A function `name` with two nested comptime loops over the 72 fields of `prefix`Wide."""
    fields = ", ".join("f%d: 1" % index for index in range(72))
    return ("def %s() -> Int\n  w = %sWide(%s)\n  total = 0\n  comptime for a in %sWide.members\n"
            "    comptime for b in %sWide.members\n      total += w[a] + w[b]\n    end\n  end\n\n  total\nend\n"
            % (name, prefix, fields, prefix, prefix))


def test_the_expansion_budget_of_a_function_does_not_depend_on_a_clean_module(ws):
    """Each function has its own budget, so a module that the cache skips cannot change the answer for another."""
    wide = "struct Wide\n" + "".join("  f%d: Int\n" % index for index in range(72)) + "end\n\n"
    (ws.project / "wide.agc").write_text(wide + heavy_loops("heavy", ""), encoding="utf-8")
    main = ws.project / "wide_main.agc"
    codes = []
    for mine in ("", heavy_loops("mine", "L.") + "\n"):
        call = "L.heavy() + mine()" if mine else "L.heavy()"
        main.write_text('import L from "wide"\n\n%sdef main() -> Void\n  puts(%s)\nend\n' % (mine, call),
                        encoding="utf-8")
        codes.append(alike_cold_and_warm(ws, main))
    assert codes == [0, 0]


def shared_instance(ws, lib, early, heavy, edited):
    """Checks main, which calls b.g (`heavy`) and a.early (`early`), both of lib; then again after `edited` replaces
    b.g. Each check answers alike cold and warm: g is charged for the instance it shares with early either way."""
    (ws.project / "lib.agc").write_text(lib, encoding="utf-8")
    (ws.project / "a.agc").write_text('import L from "lib"\n\n' + early, encoding="utf-8")
    main = ws.project / "shared_main.agc"
    main.write_text('import A from "a"\nimport B from "b"\n\n'
                    "def main() -> Void\n  puts(B.g())\n  puts(A.early())\nend\n", encoding="utf-8")
    codes = []
    for body in (heavy, edited):
        (ws.project / "b.agc").write_text('import L from "lib"\n\n' + body, encoding="utf-8")
        codes.append(alike_cold_and_warm(ws, main))
    return codes


def test_a_function_is_charged_for_an_instance_that_another_module_asked_for_first(ws):
    """The nodes of an instance count for every function that reaches it, not only for the first."""
    wide = "struct Wide\n" + "".join("  f%d: Int\n" % index for index in range(30)) + "end\n\n"
    lib = ("struct One\n  a: Int\nend\n\n" + wide + "def tpl[T](v: T) -> Int\n  x = 0\n"
           "  comptime for f in One.members\n    x += 1\n  end\n\n"
           + "".join("  x += %d\n" % k for k in range(200)) + "  x\nend\n")
    # g alone is under the budget by fewer nodes than tpl holds, so it is over only when tpl counts.
    body = "".join("      total += w[a] * %d + w[b]\n" % k for k in range(22))
    singles = "".join("  comptime for a in L.One.members\n    total += %d\n  end\n\n" % k for k in range(1000))
    heavy = ("def g() -> Int\n  w = L.Wide(%s)\n  total = 0\n" % ", ".join("f%d: 1" % k for k in range(30))
             + "  comptime for a in L.Wide.members\n    comptime for b in L.Wide.members\n" + body
             + "    end\n  end\n\n" + singles + "  total + L.tpl(1)\nend\n")
    edited = heavy.replace("total + L.tpl", "total - L.tpl")
    codes = shared_instance(ws, lib, "def early() -> Int = L.tpl(1)\n", heavy, edited)
    assert codes == [1, 1]


def test_a_function_counts_an_instance_that_another_module_asked_for_first(ws):
    """Every instance that a function reaches counts toward its 1,000, not only the ones it asked for first."""
    structs = "".join("struct S%d\n  id: Int\nend\n\n" % index for index in range(1001))
    lib = structs + ("def describe[T](value: T) -> String\n  parts: List[String] = []\n"
                     "  comptime for field in T.members\n    parts = parts.push(\"#{field.name}=#{value[field]}\")\n"
                     "  end\n\n  parts.join(\",\")\nend\n")
    calls = "".join("  out += L.describe(L.S%d(id: %d))\n" % (index, index) for index in range(1001))
    heavy = "def g() -> String\n  out = \"\"\n" + calls + "  out\nend\n"
    codes = shared_instance(ws, lib, "def early() -> String = L.describe(L.S0(id: 0))\n", heavy,
                            heavy.replace('out = ""', 'out = "-"'))
    assert codes == [1, 1]


def wide_template(name, tail):
    """A template `name` with a 30x30 comptime loop of four lines over Wide, whose result adds `tail`."""
    fields = ", ".join("f%d: 1" % index for index in range(30))
    lines = "".join("      total += w[a] * %d + w[b]\n" % k for k in range(4))
    return ("def %s[T](v: T) -> Int\n  w = Wide(%s)\n  total = 0\n  comptime for a in Wide.members\n"
            "    comptime for b in Wide.members\n%s    end\n  end\n\n  %s\nend\n\n" % (name, fields, lines, tail))


def test_the_expansion_limit_is_reported_at_the_function_alike_cold_and_warm(ws):
    """A function past its budget is reported at its name, whichever instance or module was checked first."""
    wide = "struct Wide\n" + "".join("  f%d: Int\n" % index for index in range(30)) + "end\n\n"
    lib = ("struct One\n  a: Int\nend\n\n" + wide + wide_template("leaf", "total")
           + wide_template("left", "total + leaf(v)") + wide_template("right", "total + leaf(v)"))
    singles = "".join("  comptime for a in L.Wide.members\n    total += %d\n  end\n\n" % k for k in range(961))

    def heavy(ones):
        more = "".join("  comptime for a in L.One.members\n    total += %d\n  end\n\n" % k for k in range(ones))
        return "def g() -> Int\n  total = 0\n" + singles + more + "  total + L.left(1) + L.right(1)\nend\n"

    codes = shared_instance(ws, lib, "def early() -> Int = L.leaf(1)\n", heavy(28), heavy(29))
    assert codes == [0, 1]


def test_a_template_of_a_clean_module_is_checked_again_for_a_changed_caller(ws):
    """The stub of a module keeps the body of its templates, which each new instance checks again."""
    main = ws.project / "tpl_main.agc"
    steps = [
        'puts(Tpl.cells(Row(name: "a", size: 1)))',
        'puts(Tpl.cells(Row(name: "b", size: 2)))',
        "puts(Tpl.cells(5))",
        'puts(Tpl.cells(Row(name: "c", size: 2)).size + Tpl.plain(1))',
    ]
    (ws.project / "tpl.agc").write_text(TEMPLATE, encoding="utf-8")
    codes = []
    for line in steps:
        main.write_text('import Tpl from "tpl"\n\nstruct Row\n  name: String\n  size: Int\nend\n\n'
                        "def main() -> Void\n  %s\nend\n" % line, encoding="utf-8")
        codes.append(alike_cold_and_warm(ws, main))
    assert codes == [0, 0, 1, 0]
    stubs = [path.read_bytes() for path in entries(ws) if b"def cells" in path.read_bytes()]
    assert len(stubs) == 1 and b"comptime for field in T.members" in stubs[0]
    assert b"return n + 1" not in stubs[0]
