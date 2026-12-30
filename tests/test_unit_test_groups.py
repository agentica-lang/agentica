"""`agentica test` compiles the test files of a folder together (issue #2361, compiler/bdd/bdd_group.agc).

A run of the folder must report what one run for each file reports, which compiles the file alone. That a file was
compiled with others is read from its entry of the bytecode cache: its program has a stand-in for each function that
only another file has.
"""
import json
import re
import struct

import pytest

from tests.agentica_test import POSIX_PYTHON, ROOT, host_only
from tests.package_support import Workspace, dependency
from tests.test_bytecode_cache import GREETER, agentica, split, stamp
from tests.test_check_groups import steps, wide
from tests.test_cli_check import lay_out

STAND_IN = b"<function of another root>"
SEED = ("--seed", "7")

SHARED = '''TABLE = [1, 2, 3].map do |x| x * 10 end
SLOW = (1..40).to_a
FAILS = [1, 2].map { |x| 10 / (x - 1) }.size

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

def total[T](value: T) -> Int
  sum = 0
  comptime for field in T.members
    comptime if field.type == Int
      sum += value[field] + FAILS
    end
  end

  sum
end

def described[T](value: T) -> String
  names: List[String] = []
  comptime for field in T.members
    names = names.push(field.name)
  end

  "#{names.join(",")} #{total(value)}"
end
'''

# Two modules large enough that the files over each are a group of their own (the limit of `groups`).
BIG = {"big_a": 600, "big_b": 400}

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
    "bad_import_too": (0, False, '''import {bad} from "../src/bad"
import {limit} from "../src/shared"

def test_t() -> Result[Void] = Test.assert(bad() == limit(), "no")
'''),
    "bad_parse": (0, False, "def test_t( -> Result[Void] = ok()\n"),
    "bad_type": (0, False, '''import {limit} from "../src/shared"

def test_t() -> Result[Void] = Test.assert(limit() == "a", "no")
'''),
    "bad_utf8": (0, False, b"# \xff\n"),
    "bare": (1, True, '''def test_bare() -> Result[Void] = ok()
'''),
    "generics": (3, True, '''import Shared from "../src/shared"

struct Pair
  left: Int
end

def test_fails_inside() -> Result[Void] = Test.assert(Shared.row(Pair(left: 1), 9) == "", "no")

def test_row() -> Result[Void] = Test.assert(false, Shared.row(Pair(left: 1), 0))

def test_user() -> Result[Void] = Test.assert(false, Shared.row(Shared.User(name: "u"), 1))
'''),
    "generics_other": (3, True, '''import Shared from "../src/shared"

struct Pair
  up: String
end

def test_fails_inside() -> Result[Void] = Test.assert(Shared.row(Pair(up: "x"), 9) == "", "no")

def test_row() -> Result[Void] = Test.assert(false, Shared.row(Pair(up: "x"), 0))

def test_trace() -> Result[Void] = Test.assert(Shared.third([1]) == 1, "no")
'''),
    "generics_unread": (1, True, '''import Shared from "../src/shared"

struct Name
  text: String
end

def test_row() -> Result[Void] = Test.assert(false, Shared.described(Name(text: "x")))
'''),
    "generics_twice": (1, False, '''import Pairs from "../src/pairs"
import Shared from "../src/shared"

struct Pair
  mine: Int
end

def test_both() -> Result[Void]
  Test.assert(false, "#{Shared.row(Pair(mine: 1), 0)} #{Shared.row(Pairs.Pair(), 9)}")
end
'''),
    "host_call": (0, False, '''host module Serial
  def open(path: String) -> Bool
end

def test_open() -> Result[Void] = Test.assert(Serial.open("x"), "no")
'''),
    "host_one": (1, False, '''host module Serial
  def open(path: String) -> Bool
end

def test_host() -> Result[Void] = ok()
'''),
    "host_resource": (1, False, '''host module Bus
  resource Port
end

def test_host() -> Result[Void] = ok()
'''),
    "host_two": (1, False, '''host module Serial
  def open(path: String) -> Bool
end

def test_host() -> Result[Void] = ok()
'''),
    "imported": (0, False, '''def twice(n: Int) -> Int = n * 2

def test_twice() -> Result[Void] = Test.assert(false, "never runs")

def main() -> Void
  Test.run([Test.test("other", -> { ok() })])
end
'''),
    "an_importer": (1, True, '''import {twice} from "imported_test"

def test_twice() -> Result[Void] = Test.assert(twice(2) == 4, "no")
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
    "native": (1, False, '''extern "no_such_library"
  def labs(n: C.Long) -> C.Long
end

def test_native() -> Result[Void] = ok()
'''),
    "native_call": (1, False, '''def test_native() -> Result[Void]
  found = Native .load("no_such_library")
  Test.assert(!found.ok?, "no")
end
'''),
    "native_import": (1, False, '''import Null from "../src/null"

def test_native() -> Result[Void] = Test.assert(Null.null?(), "no")
'''),
    "no_main": (0, False, '''def nothing() -> Int = 1
'''),
    "regex": (1, True, '''import Regex from "std/regex"
import {limit} from "../src/shared"

def test_regex() -> Result[Void] = Test.assert(Regex.match?("a#{limit()}", /^a[0-9]+$/), "no")
'''),
    "regex_too": (1, True, '''import Regex from "std/regex"

def test_regex() -> Result[Void] = Test.assert(Regex.match?("b1", /^a[0-9]+$/), "no match")
'''),
    "schema": (1, True, '''import Shared from "../src/shared"

struct User
  id: Int
end

struct Both
  own: User
  others: List[Shared.User]
end

def test_schema() -> Result[Void] = Test.assert(false, JSON.encode(JSON.schema(Both)))
'''),
    "codec_schema": (1, True, '''import {User} from "../src/shared"

def test_schema() -> Result[Void] = Test.assert(false, JSON.encode(User.codec.schema))
'''),
    "starts_badly_inside": (0, True, '''import Shared from "../src/shared"

struct Age
  years: Int
end

def test_never() -> Result[Void] = Test.assert(Shared.described(Age(years: 1)) == "", "no")
'''),
    "starts_badly": (0, True, '''import {limit} from "../src/shared"

BROKEN = [1, 2].map do |x| 10 / (x - 1) end

def test_never() -> Result[Void] = Test.assert(limit() == BROKEN.size, "no")
'''),
    "unused": (0, False, '''import Shared from "../src/shared"

def test_t() -> Result[Void] = ok()
'''),
    # Loaded last, after files that are left out: nothing else has a value of this record, and no line names its type.
    "zone": (1, True, '''def test_record() -> Result[Void]
  info = File.stat("agentica.toml").unwrap!
  Test.assert(info.size_bytes > 0, "no")
end
'''),
}


for _module in BIG:
    for _at in "12":
        FILES[f"{_module}{_at}"] = (1, True, f'''import {{size}} from "../src/{_module}"

def test_size() -> Result[Void] = Test.assert(size() == 1, "no")
''')

# In the order of a run.
NAMES = sorted(FILES, key=lambda name: f"{name}_test.agc")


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
    (folder / "src" / "pairs.agc").write_text("struct Pair\n  theirs: Int = 7\nend\n", encoding="utf-8")
    (folder / "src" / "null.agc").write_text("def null?() -> Bool = Native.null?(Native.null())\n", encoding="utf-8")
    for name, lines in BIG.items():
        own = "".join(word.capitalize() for word in name.split("_"))
        text = f"struct {own}\n  n: Int\nend\n\ndef size() -> Int = {own}(n: 1).n\n\n" + f"# {'x' * 98}\n" * lines
        (folder / "src" / f"{name}.agc").write_text(text, encoding="utf-8")
    for name, source in files.items():
        data = source if isinstance(source, bytes) else source.encode("utf-8")
        (folder / "test" / f"{name}_test.agc").write_bytes(data)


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


@pytest.mark.parametrize("options", [[], ["--jobs", "4"], ["--isolate"], ["--coverage"], ["--deny-native"]], ids=" ".join)
def test_a_folder_reports_what_one_run_for_each_file_reports(project, tmp_path, options):
    alone, codes, lines = [], [], {}
    for name in NAMES:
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
    refused = {"native", "native_call", "native_import", "host_call"} if "--deny-native" in options else set()
    for step in ("compiled", "from the cache", "from the entries of the files they import"):
        if step.startswith("from the entries"):
            for path in (together / "bytecode").glob("*.agcb"):
                path.unlink()
            assert any(b"null.agc" in path.read_bytes() for path in (together / "bytecode").glob("*.mod"))
        code, files = report(project, together, *options, "test")
        assert [name for name, one, other in zip(NAMES, files, alone) if one != other] == []
        assert len(files) == len(alone) == len(NAMES)
        assert code == max(codes)
        assert [len(file["scenarios"]) for file in files] == [
            0 if name in refused else FILES[name][0] for name in NAMES]
        if "--coverage" in options:
            assert covered(project) == lines
    if "--coverage" in options:
        # The program of a file that reads no module, compiled with files that do, lists none.
        report(project, together, *options, "test/bare_test.agc")
        assert covered(project) == {}
    assert grouped(together) == sorted(name for name, (_, joined, _) in FILES.items() if joined)
    # The files over each large module were linked again without the others.
    for name in BIG:
        program = split(next((together / "bytecode").glob(f"{name}1_test*")))[1]
        assert [other in program for other in (b"BigA", b"BigB")] == [name == "big_a", name == "big_b"]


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
        (lambda: (test / "d_test.agc").rename(test / "e_test.agc"), ["test"], "e", {"b": False, "c": True, "e": True}),
    ]
    for at, (change, words, written, passes) in enumerate(steps):
        change()
        before = {entry.name: stamp(entry) for entry in (cache / "bytecode").glob("*.agcb")}
        _, files = report(tmp_path, cache, *words)
        after = {entry.name: stamp(entry) for entry in (cache / "bytecode").glob("*.agcb")}
        ran = {file["path"][-len("a_test.agc")]: file["scenarios"][0]["status"] == "passed" for file in files}
        assert ran == passes, (at, files)
        assert "".join(sorted(name[0] for name in after if after[name] != before.get(name))) == written, at


IMPORTED = FILES["imported"][2]


@pytest.mark.parametrize("name", ["unused", "Other.missing"])
@pytest.mark.parametrize("through", ["imported_test", "helper"])
def test_a_test_file_that_a_file_that_does_not_link_imports_keeps_its_own_check(tmp_path, through, name):
    importer = f'''import {{twice}} from "{through}"
import Other from "../src/shared"

def test_a() -> Result[Void] = Test.assert(twice(2) == 4, "no")
'''
    broken = importer if name == "unused" else importer.replace("== 4", "== Other.missing()")
    fixed = importer.replace('import Other from "../src/shared"\n', "")
    write(tmp_path, {"a": broken, "imported": IMPORTED, "z": GOOD % 10})
    (tmp_path / "test" / "helper.agc").write_text('import Imported from "imported_test"\n\nexport Imported.twice\n')
    cache = private(tmp_path / "cache")
    for source, wrong in ((broken, True), (fixed, False)):
        (tmp_path / "test" / "a_test.agc").write_text(source, encoding="utf-8")
        status, files = report(tmp_path, cache, "test")
        assert status != 0
        assert "CHECK-TEST-MAIN" in json.dumps(files[1]), files
        assert files[1]["scenarios"] == []
        assert ("CHECK-" in json.dumps(files[0])) == wrong, files


@host_only(not POSIX_PYTHON, "a symbolic link needs no privilege on a POSIX system")
def test_two_links_to_one_test_file_report_as_two_files(tmp_path):
    write(tmp_path, {name: GOOD % 11 for name in "ab"})
    for name in "cd":
        (tmp_path / "test" / f"{name}_test.agc").symlink_to("a_test.agc")
    alone = [report(tmp_path, private(tmp_path / name), f"test/{name}_test.agc")[1][0] for name in "abcd"]
    code, files = report(tmp_path, private(tmp_path / "cache"), "test")
    assert files == alone
    assert code == 1


SLUG = '''import Regex from "std/regex"

@Derivation(slug)
def slug[T](value: T) -> String
  out = ""
  comptime for field in T.members
    if Regex.match?(field.name, /\\d/)
      out += field.name
    end
  end

  out
end
'''

TEXTS = '''def texts[T](value: T) -> List[String]
  out: List[String] = []
  comptime for field in T.members
    comptime if field.type.struct?
      out = out.push(value[field].slug)
    else
      out = out.push(field.name)
    end
  end

  out
end
'''

PLAIN = '''import Shared from "../src/shared"

struct Plain
  n: Int
end

def test_t() -> Result[Void] = Test.assert(Shared.texts(Plain(n: 1)) == ["n"], "no")
'''


def test_a_file_does_not_build_the_regex_of_a_module_that_only_another_file_reaches(tmp_path):
    # `derives` makes an instance of the shared template that reaches the regex literal of slug.agc. The comments make
    # std/regex, which only `derives` reads, small beside the module that all share, so that they are one group.
    constant = PLAIN.replace("struct", 'WANTED = ["n", "m"]\n\nstruct', 1).replace('["n"],', "WANTED.take(1),")
    derives = '''import Shared from "../src/shared"
import Slug from "../src/slug"

@Derive(Slug.slug)
struct Tag
  n1: Int
end

struct Holder
  tag: Tag
end

def test_t() -> Result[Void] = Test.assert(Shared.texts(Holder(tag: Tag(n1: 1))) == ["n1"], "no")
'''
    files = {"constant": constant, "derives": derives, "no_constant": PLAIN}
    write(tmp_path, files, shared=TEXTS + "\n" + f"# {'x' * 98}\n" * 1000)
    (tmp_path / "src" / "slug.agc").write_text(SLUG, encoding="utf-8")
    code, reported = report(tmp_path, private(tmp_path / "cache"), "test")
    assert code == 0, reported
    assert [file["scenarios"][0]["status"] for file in reported] == ["passed"] * 3
    assert grouped(tmp_path / "cache") == sorted(files)


def test_two_groups_over_one_module_parse_it_once(tmp_path):
    """Counted in VM steps: a folder with two groups costs less than a run for each, which parses the module too."""
    use = 'import S from "../shared"\n%s\ndef test_t() -> Result[Void] = Test.assert(S.f1(%s, "a") == "a2", "no")\n'
    lay_out(tmp_path, {
        "agentica.toml": 'name = "two"\n', "shared.agc": wide("f", 300),
        "big.agc": "def one() -> Int = 1\n\n" + f"# {'x' * 98}\n" * 1500,
        **{f"test/{name}_test.agc": use % (('import B from "../big"\n', "B.one()") if "a" in name else ("", "1"))
           for name in ("a1", "a2", "b1", "b2")}})
    first, second = (steps(tmp_path, name, False, *(f"test/{name}{at}_test.agc" for at in (1, 2)), verb="test")
                     for name in "ab")
    both = steps(tmp_path, "both", False, "test", verb="test")
    assert both < first + second, (first, second, both)
    programs = programs_of(tmp_path / "both")
    assert [b"big.agc" in programs[name] for name in sorted(programs)] == [True, True, False, False]
    assert all(STAND_IN in program for program in programs.values())


WORDS = '''import Regex from "std/regex"

def digits?(text: String) -> Bool = Regex.match?(text, /^[0-9]+$/)

def named[T](value: T) -> Int
  count = 0
  comptime for field in T.members
    if value[field].inspect != "" and Regex.match?(field.name, /^n[a-z]*$/)
      count += 1
    end
  end

  count
end
'''


def test_a_program_has_the_same_bytes_whatever_was_compiled_before_it(tmp_path):
    # The name of a regex constant has the id of its node, and the trees of a run keep the ids of their first parse.
    imports = 'import Regex from "std/regex"\nimport Words from "../src/words"\n'
    # Two types of one name in a template: the file is compiled alone.
    twice = 'import Pairs from "../src/pairs"\n' + imports + '''
struct Pair
  n: Int
end

def test_t() -> Result[Void]
  Test.assert(Words.named(Pair(n: 1)) > Words.named(Pairs.Pair()) and Regex.match?("a", /^a$/), "no")
end
'''
    twin = imports + '''
struct Own
  %s: Int = 1
end

def test_t() -> Result[Void]
  Test.assert(Words.digits?("1") and Regex.match?("a", /^a+$/) and Words.named(Own()) == 1, "no")
end
'''
    write(tmp_path, {"other": GOOD % 10, "twice": twice, "x": twin % "n", "y": twin % "no"})
    (tmp_path / "src" / "words.agc").write_text(WORDS, encoding="utf-8")
    (tmp_path / "more").mkdir()
    for name in ("x", "y"):
        text = (tmp_path / "test" / f"{name}_test.agc").read_text(encoding="utf-8")
        (tmp_path / "more" / f"{name}_more_test.agc").write_text(text, encoding="utf-8")
    run = {}
    for name, words in {"all": ["test", "more"], "more": ["more"], "twice": ["test/twice_test.agc"]}.items():
        assert report(tmp_path, private(tmp_path / f"run-{name}"), *words)[0] == 0
        run[name] = programs_of(tmp_path / f"run-{name}")
    assert grouped(tmp_path / "run-all") == ["x", "x_more", "y", "y_more"]
    assert all(b"regex#" in program for program in {**run["more"], **run["twice"]}.values())
    assert {**run["more"], **run["twice"]}.items() <= run["all"].items()


def programs_of(cache):
    """{name of the test file: its cached program}."""
    return {entry.name.split("_test.agc")[0]: split(entry)[1] for entry in (cache / "bytecode").glob("*.agcb")}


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


def test_the_loader_knows_no_other_instruction_that_names_a_function():
    # A root keeps the functions that its instructions name (`names_function?` in compiler/lower/lower_roots.agc).
    source = (ROOT / "vm" / "loader.c").read_text(encoding="utf-8")
    checks = source.split('"function index out of range"')[:-1]
    names = [re.findall(r"case AGC_OP_(\w+):", part.rsplit("break;", 1)[1]) for part in checks]
    assert names == [["CALL", "TAIL_CALL"], ["CLOSURE"]]
