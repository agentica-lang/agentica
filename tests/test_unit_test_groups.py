"""`agentica test` compiles the test files of a folder together (issue #2361, compiler/bdd/bdd_group.agc).

A run of the folder must report what one run for each file reports, which compiles the file alone. That a file was
compiled with others is read from its entry of the bytecode cache: its program has a stand-in for each function that
only another file has.
"""
import json
import struct

import pytest

from tests.package_support import Workspace, dependency
from tests.test_bytecode_cache import GREETER, agentica, split, stamp

STAND_IN = b"<function of another root>"
SEED = ("--seed", "7")

SHARED = '''TABLE = [1, 2, 3].map do |x| x * 10 end
SLOW = (1..40).to_a

struct User
  name: String
  age: Int = 3
end

def limit() -> Int = TABLE[0]

def slow() -> Int = SLOW.size

def third(xs: List[Int]) -> Int = xs[2]

def row[T](value: T, at: Int) -> String
  out: List[String] = []
  comptime for field in T.members
    out = out.push("#{field.name}=#{value[field].inspect}")
  end

  out[at]
end
'''

# Each file with the number of its tests that run and whether it is compiled with the others.
FILES = {
    "assert": (2, True, '''import {limit, User} from "../src/shared"

struct Case
  n: Int
end

def test_passes() -> Result[Void] = Test.assert(helper() == 10, "no")

def test_prints() -> Result[Void]
  puts("printed")
  Test.assert(false, "#{Case(n: 1).inspect} #{User(name: "x").inspect}")
end

private

def helper() -> Int = limit()
'''),
    "bad_import": (0, False, '''import {bad} from "../src/bad"

def test_t() -> Result[Void] = Test.assert(bad() == 1, "no")
'''),
    "bad_type": (0, False, '''import {limit} from "../src/shared"

def test_t() -> Result[Void] = Test.assert(limit() == "a", "no")
'''),
    "both_mains": (0, False, '''def test_t() -> Result[Void] = ok()

def main() -> Void
  puts("x")
end
'''),
    "generics": (3, True, '''import Shared from "../src/shared"

struct Pair
  left: Int
end

def test_fails_inside() -> Result[Void] = Test.assert(Shared.row(Pair(left: 1), 9) == "", "no")

def test_row() -> Result[Void] = Test.assert(false, Shared.row(Pair(left: 1), 0))

def test_user() -> Result[Void] = Test.assert(false, Shared.row(Shared.User(name: "u"), 1))
'''),
    "imports_test": (1, False, '''import {test_passes} from "assert_test"

def test_other() -> Result[Void] = test_passes()
'''),
    "instances": (3, True, '''import Shared from "../src/shared"

struct Pair
  up: String
end

def test_fails_inside() -> Result[Void] = Test.assert(Shared.row(Pair(up: "x"), 9) == "", "no")

def test_row() -> Result[Void] = Test.assert(false, Shared.row(Pair(up: "x"), 0))

def test_trace() -> Result[Void] = Test.assert(Shared.third([1]) == 1, "no")
'''),
    "json": (1, True, '''import {slow} from "../src/shared"

enum Kind
  One
  Two(Int)
end

struct Case
  kind: String
  other: Int = 7
end

def test_decode() -> Result[Void]
  good = JSON.decode("{\\"kind\\": \\"a\\"}", Case)
  bad = JSON.decode("{\\"kind\\": 1}", Case)
  Test.assert(false, "#{helper()} #{good.inspect} #{bad.message} #{Kind.Two(1).inspect}")
end

private

def helper() -> Int = slow()
'''),
    "no_main": (0, False, '''def nothing() -> Int = 1
'''),
    "schema": (1, False, '''import {User} from "../src/shared"

def test_schema() -> Result[Void] = Test.assert(false, JSON.encode(JSON.schema(User)))
'''),
    "starts_badly": (0, True, '''import {limit} from "../src/shared"

BROKEN = [1, 2].map do |x| 10 / (x - 1) end

def test_never() -> Result[Void] = Test.assert(limit() == BROKEN.size, "no")
'''),
    "unused": (0, False, '''import Shared from "../src/shared"

def test_t() -> Result[Void] = ok()
'''),
}


@pytest.fixture(scope="module")
def project(tmp_path_factory):
    folder = tmp_path_factory.mktemp("group")
    write(folder, {name: source for name, (_, _, source) in FILES.items()})
    return folder


def write(folder, files, shared=SHARED):
    (folder / "src").mkdir(parents=True, exist_ok=True)
    (folder / "test").mkdir(exist_ok=True)
    (folder / "agentica.toml").write_text('name = "demo"\n', encoding="utf-8")
    (folder / "src" / "shared.agc").write_text(shared, encoding="utf-8")
    (folder / "src" / "bad.agc").write_text('def bad() -> Int = "x"\n', encoding="utf-8")
    for name, source in files.items():
        (folder / "test" / f"{name}_test.agc").write_text(source, encoding="utf-8")


def report(folder, cache, *words, **extra):
    """(exit code, the files of the report without the times) of a test run."""
    done = agentica(folder, *SEED, "--json", "test", *words, AGENTICA_BUILD_DIR=str(cache), **extra)
    assert done.stderr == "", done.stderr
    return done.code, without_times(json.loads(done.stdout)["files"])


def without_times(value):
    if isinstance(value, dict):
        return {key: without_times(item) for key, item in value.items() if key != "duration_ms"}
    return [without_times(item) for item in value] if isinstance(value, list) else value


def covered(folder):
    """{file: {line: count}} of the LCOV report."""
    files, lines = {}, {}
    for line in (folder / "coverage" / "lcov.info").read_text(encoding="utf-8").splitlines():
        if line.startswith("SF:"):
            lines = files.setdefault(line[3:], {})
        elif line.startswith("DA:"):
            at, count = line[3:].split(",")
            lines[int(at)] = int(count)
    return files


def grouped(cache):
    """The names of the files whose cached program was compiled with others."""
    return sorted(entry.name.split("_test.agc")[0] for entry in (cache / "bytecode").glob("*.agcb")
                  if STAND_IN in split(entry)[1])


def private(folder):
    folder.mkdir(mode=0o700)
    return folder


@pytest.mark.parametrize("options", [[], ["--jobs", "4"], ["--isolate"], ["--coverage"]], ids=" ".join)
def test_a_folder_reports_what_one_run_for_each_file_reports(project, tmp_path, options):
    alone, codes, lines = [], [], {}
    for name in FILES:
        code, files = report(project, private(tmp_path / name), *options, f"test/{name}_test.agc")
        assert grouped(tmp_path / name) == []
        codes.append(code)
        alone += files
        if "--coverage" in options and files[0]["scenarios"]:
            # The report of a folder leaves its test files out; alone, a file that is imported is no test file.
            for file, counts in covered(project).items():
                if file.startswith("test/"):
                    continue
                total = lines.setdefault(file, {})
                for line, count in counts.items():
                    total[line] = total.get(line, 0) + count
    together = private(tmp_path / "together")
    for _ in ("compiled", "from the cache"):
        code, files = report(project, together, *options, "test")
        assert files == alone
        assert code == max(codes) == 1
        assert [len(file["scenarios"]) for file in files] == [count for count, _, _ in FILES.values()]
        if "--coverage" in options:
            assert covered(project) == lines
    assert grouped(together) == [name for name, (_, joined, _) in FILES.items() if joined]


def test_the_projects_of_one_run_keep_their_own_modules_and_dependencies(tmp_path):
    source = '''import Greet from "pkg/greeter/greet"
import {limit} from "../src/shared"

def test_%s() -> Result[Void] = Test.assert(false, "#{limit()} #{Greet.hello()}")
'''
    for name, limit, tag in (("one", 1, "v1.0.0"), ("two", 2, "v2.0.0")):
        ws = Workspace(tmp_path / name)
        write(ws.project, {"a": source % "a", "b": source % "b"}, shared=f"def limit() -> Int = {limit}\n")
        ws.add_package("greeter", GREETER, {"greet.agc": f'def hello() -> String = "{tag}"\n'}, tag=tag)
        ws.write_manifest({"greeter": dependency(GREETER, tag=tag)})
        ws.write_lock()
    code, files = report(tmp_path, private(tmp_path / "cache"), "one/project/test", "two/project/test",
                         AGENTICA_PATH="", **ws.cache_variables)
    assert code == 1
    messages = [item["error"]["message"] for file in files for item in file["scenarios"]]
    assert messages == ["1 v1.0.0", "1 v1.0.0", "2 v2.0.0", "2 v2.0.0"], files
    assert grouped(tmp_path / "cache") == ["a", "a", "b", "b"]


GOOD = '''import {limit} from "../src/shared"

def test_t() -> Result[Void] = Test.assert(limit() == %d, "limit")
'''


def test_an_edit_compiles_again_the_files_that_read_it_and_no_other(tmp_path):
    write(tmp_path, {name: GOOD % 10 for name in "abc"})
    cache = private(tmp_path / "cache")
    test = tmp_path / "test"
    changed = SHARED.replace("x * 10", "x * 20")
    # What is done, the words of the run, the files whose entry is written, and the status of each test that runs.
    steps = [
        (lambda: None, ["test/a_test.agc"], "a", {"a": True}),
        (lambda: None, ["test"], "bc", {"a": True, "b": True, "c": True}),
        (lambda: None, ["test/b_test.agc"], "", {"b": True}),
        (lambda: (test / "b_test.agc").write_text(GOOD % 11), ["test"], "b", {"a": True, "b": False, "c": True}),
        (lambda: (tmp_path / "src/shared.agc").write_text(changed), ["test"], "abc", {"a": False, "b": False, "c": False}),
        (lambda: (test / "c_test.agc").write_text(GOOD % 20), ["test/c_test.agc"], "c", {"c": True}),
        (lambda: (test / "d_test.agc").write_text(GOOD % 20), ["test"], "d", {"a": False, "b": False, "c": True, "d": True}),
        (lambda: (test / "a_test.agc").unlink(), ["test"], "", {"b": False, "c": True, "d": True}),
    ]
    for at, (change, words, written, passes) in enumerate(steps):
        change()
        before = {entry.name: stamp(entry) for entry in (cache / "bytecode").glob("*.agcb")}
        _, files = report(tmp_path, cache, *words)
        after = {entry.name: stamp(entry) for entry in (cache / "bytecode").glob("*.agcb")}
        ran = {file["path"][-len("a_test.agc")]: file["scenarios"][0]["status"] == "passed" for file in files}
        assert ran == passes, (at, files)
        assert "".join(sorted(name[0] for name in after if after[name] != before.get(name))) == written, at


def functions(program, name):
    """The function records of `program` from the first whose name ends with `name`: (name, offset of its code, count)."""
    end = program.index(name) + len(name)
    start = next(at for at in range(end - 5, 0, -1) if struct.unpack_from("<I", program, at)[0] == end - at - 4)
    while True:
        size, = struct.unpack_from("<I", program, start)
        count, = struct.unpack_from("<I", program, start + 4 + size + 20)
        code = start + 4 + size + 24
        yield program[start + 4:start + 4 + size], code, count
        start = code + count * 12


def test_a_call_of_a_function_of_another_file_ends_the_run(tmp_path):
    write(tmp_path, {"a": GOOD % 10, "b": GOOD.replace("limit()", "slow()").replace("{limit}", "{slow}") % 40})
    cache = private(tmp_path / "cache")
    assert report(tmp_path, cache, "test")[0] == 0
    entry = next((cache / "bytecode").glob("a_test*"))
    program = bytearray(split(entry)[1])
    _, code, count = next(functions(program, b"<start>"))
    calls = [at for at in range(code, code + count * 8, 8) if program[at] == 17]
    first = struct.unpack_from("<I", program, calls[0] + 4)[0]
    records = functions(program, b"::TABLE")
    stand_in = next(first + at for at, (name, _, _) in enumerate(records) if name == STAND_IN)
    tail = next(at for at in range(code, code + count * 8, 8) if program[at] == 39)
    struct.pack_into("<I", program, tail + 4, stand_in)
    (tmp_path / "patched.agcb").write_bytes(program)
    done = agentica(tmp_path, "run", "--", "patched.agcb")
    assert done.code == 1 and "RUNTIME-INTERNAL" in done.stderr, done.stderr
