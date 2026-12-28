"""The `@Native(pure)` mark above a def and `@Native(pure, file)` as the first lines of a file (docs/grammar/05-syntax.md,
06-semantics.md), through the CLI.

The rows check programs with `--json check` and assert the code and the source text the range covers (and its start
when that text is not unique), never the message.
"""

import re

import pytest

from tests.agentica_test import cli, run, vm_environment
from tests.span_support import where
from tests.spec_support import assert_rule, check_many

MARK = "@Native(pure)\n"
FILE = "@Native(pure, file)\n\n"
DOUBLE = "def double(x: Int) -> Int = x * 2\n\n"
MAIN = "def main() -> Void\n  puts(double(2))\nend\n"
PROGRAM = DOUBLE + MAIN
# A marked generic function that calls one of another file, which is a template when its body has a comptime form.
TWICE = ('import H from "helper"\n\nstruct Dot\n  x: Int\nend\n\n' + MARK +
         "def twice[T](x: T) -> Int = H.show(x) * 2\n\ndef main() -> Void\n  puts(twice(Dot(x: 1)))\nend\n")
SHOW = "def show[T](x: T) -> Int = 1\n"
SHOW_FIELDS = "def show[T](x: T) -> Int\n  n = 0\n  comptime for field in T.members\n    n += 1\n  end\n\n  n\nend\n"


def imported(helper):
    return {"main.agc": 'import H from "helper"\n\ndef main() -> Void\n  puts(H.double(2))\nend\n',
            "helper.agc": helper}


# (name, program, code, the text the range covers, the (line, column) where it starts)
ROWS = [
    ("a marked function", MARK + PROGRAM, None, None, None),
    ("a doc block above the mark", "## Twice.\n" + MARK + PROGRAM, None, None, None),
    ("a marked file", FILE + PROGRAM, None, None, None),
    ("a module doc after the mark of a file", FILE + "## The doubling.\n\n" + PROGRAM, None, None, None),
    ("comments above the mark of a file", "# generated\n\n" + FILE + PROGRAM, None, None, None),
    ("a #! line above the mark of a file", "#!/usr/bin/env agentica\n" + FILE + PROGRAM, None, None, None),
    ("a marked function in a module block",
     "module M\n  @Native(pure)\n  def one() -> Int = 1\nend\n\n" + PROGRAM, None, None, None),
    ("a marked file whose functions are in a module block",
     FILE + "module M\n  def double(x: Int) -> Int = x * 2\nend\n\ndef main() -> Void\n  puts(M.double(2))\nend\n",
     None, None, None),
    ("a marked generic function", MARK + "def same[T](x: T) -> T = x\n\ndef main() -> Void\n  puts(same(1))\nend\n",
     None, None, None),
    ("a marked function that calls another file's generic", {"main.agc": TWICE, "helper.agc": SHOW},
     None, None, None),
    ("a marked function that another file's comptime makes a template",
     {"main.agc": TWICE, "helper.agc": SHOW_FIELDS}, None, None, None),
    ("a marked function that reads and prints", MARK + "def shout() -> Void\n  puts(1)\nend\n\n" + PROGRAM,
     None, None, None),
    ("a marked imported file", imported(FILE + "def double(x: Int) -> Int = x * 2\n"), None, None, None),
    ("a struct with derived methods in a marked file",
     FILE + "@Derive(key)\nstruct Dot\n  x: Int\nend\n\n" + PROGRAM, None, None, None),
    ("a struct called Native", "struct Native\n  x: Int\nend\n\n" + PROGRAM, None, None, None),
    ("an unknown attribute", "@Nativ(pure)\n" + PROGRAM, "CHECK-UNKNOWN-ATTRIBUTE", "Nativ", None),
    ("an unknown word", "@Native(pur)\n" + PROGRAM, "CHECK-NATIVE-MARK", "pur", None),
    ("a second word", "@Native(pure, fast)\n" + PROGRAM, "CHECK-NATIVE-MARK", "fast", None),
    ("a name after an alias", "@Native(Orm.pure)\n" + PROGRAM, "CHECK-NATIVE-MARK", "Orm.pure", None),
    ("an unknown word of a file", "@Native(file)\n\n" + PROGRAM, "CHECK-NATIVE-MARK", "file", None),
    ("the words of a file in the other order", "@Native(file, pure)\n\n" + PROGRAM,
     "CHECK-NATIVE-MARK", "file", None),
    ("no words", "@Native()\n" + PROGRAM, "PARSE-UNEXPECTED-TOKEN", ")", (1, 9)),
    ("a word twice", "@Native(pure, pure)\n" + PROGRAM, "CHECK-DUPLICATE-ATTRIBUTE", "pure", (1, 15)),
    ("a mark twice", MARK + MARK + PROGRAM, "CHECK-DUPLICATE-ATTRIBUTE", "Native", (2, 2)),
    ("a function mark in a marked file", FILE + MARK + PROGRAM, "CHECK-DUPLICATE-ATTRIBUTE", "Native", (3, 2)),
    ("a mark above a struct", MARK + "struct Dot\n  x: Int\nend\n\n" + PROGRAM,
     "CHECK-UNKNOWN-ATTRIBUTE", "Native", None),
    ("a mark beside @Derive", "@Derive(key)\n" + MARK + "struct Dot\n  x: Int\nend\n\n" + PROGRAM,
     "CHECK-UNKNOWN-ATTRIBUTE", "Native", None),
    ("a mark above an enum", MARK + "enum Dot\n  A\nend\n\n" + PROGRAM, "PARSE-ATTRIBUTE-PLACE", "@Native(pure)",
     None),
    ("a mark above a module block", MARK + "module M\nend\n\n" + PROGRAM, "PARSE-ATTRIBUTE-PLACE",
     "@Native(pure)", None),
    ("a mark above a constant", MARK + "ONE = 1\n\n" + PROGRAM, "PARSE-ATTRIBUTE-PLACE", "@Native(pure)", None),
    ("a mark on a line of an extern block",
     'extern "libm.so.6"\n  @Native(pure)\n  def abs(x: C.Int32) -> C.Int32\nend\n\n' + PROGRAM,
     "PARSE-UNEXPECTED-TOKEN", "@", None),
    ("a mark on main", DOUBLE + MARK + MAIN, "CHECK-NATIVE-MARK", "Native", None),
    ("a mark on a derivation",
     "@Derivation(tag)\n" + MARK + 'def tag[T](value: T) -> String = "t"\n\n' + PROGRAM,
     "CHECK-NATIVE-MARK", "Native", None),
    ("a mark on a template",
     MARK + "def names[T](value: T) -> Int\n  n = 0\n  comptime for field in T.members\n    n += 1\n  end\n\n  n\n"
     "end\n\n" + PROGRAM, "CHECK-NATIVE-MARK", "Native", None),
    ("a mark of a file with no blank line", "@Native(pure, file)\n" + PROGRAM,
     "PARSE-MISSING-BLANK-LINE", "def", (2, 1)),
    ("a mark of a file after a declaration", DOUBLE + FILE + MAIN, "PARSE-ATTRIBUTE-PLACE",
     "@Native(pure, file)", None),
    ("a mark of a file above a def", DOUBLE + "@Native(pure, file)\n" + MAIN, "PARSE-ATTRIBUTE-PLACE",
     "@Native(pure, file)", None),
    ("a mark of a file after the module doc", "## The doubling.\n\n" + FILE + PROGRAM, "PARSE-ATTRIBUTE-PLACE",
     "@Native(pure, file)", None),
    ("a mark of a file after an import",
     {"main.agc": 'import H from "helper"\n\n' + FILE + "def main() -> Void\n  puts(H.double(2))\nend\n",
      "helper.agc": "def double(x: Int) -> Int = x * 2\n"}, "PARSE-ATTRIBUTE-PLACE", "@Native(pure, file)", None),
    ("a mark of a file twice", FILE + FILE + PROGRAM, "PARSE-ATTRIBUTE-PLACE", "@Native(pure, file)", (3, 1)),
    ("a mark of a file in a module block",
     "module M\n  @Native(pure, file)\n  def one() -> Int = 1\nend\n\n" + PROGRAM,
     "PARSE-ATTRIBUTE-PLACE", "@Native(pure, file)", None),
    ("a mark of a file without its word", "@Native(pure)\n\n" + PROGRAM, "PARSE-ATTRIBUTE-PLACE",
     "@Native(pure)", None),
    ("a mark of a file with no function", FILE + "struct Dot\n  x: Int\nend\n",
     "CHECK-NATIVE-MARK", "Native", None),
    ("a mark of a file whose only function is main", FILE + "def main() -> Void\n  puts(1)\nend\n",
     "CHECK-NATIVE-MARK", "Native", None),
    ("a mark of a file in a test file that only declares a block of C",
     FILE + 'extern "libm.so.6"\n  def abs(x: C.Int32) -> C.Int32\nend\n\ndef main() -> Void\n  puts(1)\nend\n',
     "CHECK-NATIVE-MARK", "Native", None),
]


@pytest.fixture(scope="module")
def checked(tmp_path_factory):
    return check_many([row[1] for row in ROWS], tmp_path_factory.mktemp("rules"))


@pytest.mark.parametrize("name, program, code, text, start", ROWS, ids=[row[0] for row in ROWS])
def test_rules(checked, name, program, code, text, start):
    found = checked(program)
    source = program if isinstance(program, str) else program["main.agc"]
    assert_rule(found, source, code, text if isinstance(program, str) else None)
    if start:
        assert (found["range"]["start"]["line"], found["range"]["start"]["column"]) == start, found


def test_a_mark_of_a_file_with_crlf_line_ends(tmp_path):
    path = tmp_path / "program.agc"
    path.write_bytes((FILE + PROGRAM).replace("\n", "\r\n").encode())
    result = run(cli() + ["--json", "check", str(path)])
    assert result.code == 0, result.stdout + result.stderr


@pytest.mark.parametrize("text, code, needle", [
    ("@Native(pure)\ndef test_one() -> Result[Void] = ok()\n", "CHECK-NATIVE-MARK", "Native"),
    (FILE + "def twice() -> Int = 2\n\ndef test_one() -> Result[Void] = ok()\n", None, None),
    (FILE + "def test_one() -> Result[Void] = ok()\n", "CHECK-NATIVE-MARK", "Native"),
])
def test_a_test_function_takes_no_mark(tmp_path, text, code, needle):
    path = tmp_path / "one_test.agc"
    path.write_text(text, encoding="utf-8")
    result = run(cli() + ["--json", "test", str(path)])
    if code is None:
        assert result.code == 0, result.stdout + result.stderr
    else:
        assert result.code != 0 and code in result.stdout + result.stderr, result.stdout + result.stderr
        line, column = where(text, needle)
        assert '"line":%d' % line in result.stdout + result.stderr, result.stdout + result.stderr


def test_the_mark_of_a_file_is_checked_in_an_imported_file_on_a_warm_cache(tmp_path):
    """A warm check reads a clean module from a stub, which leaves private bodies out: that must not refuse the mark of
    a file, which needs a function to mark."""
    helper = tmp_path / "helper.agc"
    main = tmp_path / "main.agc"
    helper.write_text(FILE + "def double(x: Int) -> Int = x * 2\n\nprivate\n\ndef unused(x: Int) -> Int\n  x\nend\n",
                      encoding="utf-8")
    main.write_text('import H from "helper"\n\ndef main() -> Void\n  puts(H.double(2))\nend\n', encoding="utf-8")
    only = tmp_path / "only.agc"
    only.write_text(FILE + "struct Tag\n  n: Int\nend\n\nprivate\n\ndef one() -> Int\n  1\nend\n\n"
                    "def two() -> Int\n  one()\nend\n", encoding="utf-8")
    root = tmp_path / "root.agc"
    root.write_text('import O from "only"\n\ndef main() -> Void\n  puts(O.Tag(n: 1).n)\nend\n', encoding="utf-8")
    env = vm_environment({"AGENTICA_BUILD_DIR": str(tmp_path / "build")})
    for path in (main, main, root, root):
        result = run(cli() + ["--json", "check", str(path)], env=env)
        assert result.code == 0, (path.name, result.stderr)
        path.write_text(path.read_text(encoding="utf-8") + "\n# again\n", encoding="utf-8")
    entries = [entry.read_bytes() for entry in (tmp_path / "build" / "check").glob("*.chk")]
    assert any(b"@Native(pure, file)" in entry and re.search(rb"\nstub [1-9]", entry) for entry in entries), "no stub"


def test_a_mark_adds_nothing_to_the_bytecode(tmp_path):
    """A marked program compiles to as many bytes as the same program with comments of the same length in place of the
    marks, so the mark links no module and lowers nothing. The bytes themselves hold the source text and its spans."""
    lines = [("# a plain comment..", "# comment...."), ("@Native(pure, file)", "# comment...."),
             ("# a plain comment..", "@Native(pure)")]
    sizes = []
    for index, (file_line, def_line) in enumerate(lines):
        folder = tmp_path / str(index)
        folder.mkdir()
        (folder / "main.agc").write_bytes(("%s\n\n%s\n%s" % (file_line, def_line, PROGRAM)).encode())
        result = run(cli() + ["compile", "main.agc", "-o", "out.agcb"], cwd=folder)
        assert result.code == 0, result.stderr
        sizes.append((folder / "out.agcb").stat().st_size)
    assert sizes[0] == sizes[1] == sizes[2]
    marked = run(cli() + ["run", "--", str(tmp_path / "1" / "out.agcb")])
    assert (marked.code, marked.stdout) == (0, "4\n"), marked.stderr


@pytest.mark.parametrize("source", [
    FILE + "## The doubling.\n\n## Twice.\n" + MARK + "def double(x: Int) -> Int = x * 2\n",
    "# above\n" + "@Native(pure, file) # all of it\n\n# below\n" + PROGRAM,
    "# above\n## Twice.\n@Native(pure) # this one\n" + PROGRAM,
])
def test_fmt_keeps_the_marks(tmp_path, source):
    path = tmp_path / "program.agc"
    path.write_text(source, encoding="utf-8")
    result = run(cli() + ["fmt", str(path)])
    assert result.code == 0, result.stdout + result.stderr
    assert path.read_text(encoding="utf-8") == source
    again = run(cli() + ["fmt", "--check", str(path)])
    assert again.code == 0, again.stdout + again.stderr
