"""The entry of a module (compiler/bytecode/module_entry.agc): what is written is read again and gives the same
program, and anything else is refused with an error.

tests/fixtures/frontend/entry/entry.agc writes the entries of a program, reads the ones it is given and joins them.
"""
import copy
import hashlib
import json
import random
import re

import pytest

from tests.agentica_test import FIXTURES, ROOT, compile_agc, run_vm, scaled, vm_environment
from tests.frontend_support import HERMETIC_ENVIRONMENT, fixture_roots

TINY = """def next(n: Int) -> Int = n + 1
"""

LIB = """SIZES = [1, 2, 3]
NAMES = {"a": 1, "b": 2}
LIMIT = 7
BEST = Shape.Flat

struct Opts
  n: Int = 1
  tags: List[String] = []
end

enum Shape
  Round(Float)
  Flat
  Box(Int, Int)
end

def make(n: Int, opts: Opts = Opts()) -> Opts = opts.with(n: n + SIZES[0] + LIMIT)

def area(shape: Shape) -> Float
  case shape
    Shape.Round(r) -> r * 2.5
    Shape.Flat -> 0.0
    Shape.Box(a, b) -> (a * b).to_f
  end
end
"""

ROOT_TEXT = """import Lib from "lib"
import Regex from "std/regex"
import Tiny from "tiny"

WORDS = ["x", "y"]

def main() -> Void
  opts = Lib.make(2)
  total = opts.n + Lib.Opts().tags.size + Lib.NAMES["b"]
  lines = WORDS.map do |word: String| "#{word} #{total}" end
  lines.each do |line: String| puts(line) end
  puts(Lib.area(Lib.Shape.Box(2, 3)) + Lib.area(Lib.BEST))
  puts(Tiny.next(1))
  puts(Regex.match?("ab", /a+b/))
  puts(JSON.decode("{\\"n\\": 3}", Lib.Opts).unwrap!.n)
end
"""

# A type deeper than the front end takes, in the place of DEEP in the facts: too deep for json.dumps too.
DEEP = "@deep@"
DEEP_TYPE = '{"tag":"List","values":[' * 20_000 + '{"tag":"Int","values":[]}' + "]}" * 20_000

KEYS = {"facts", "files", "code", "constants", "signatures"}


@pytest.fixture(scope="module")
def driver(tmp_path_factory):
    return compile_agc(FIXTURES / "frontend" / "entry" / "entry.agc", tmp_path_factory.mktemp("entry") / "entry.agcb")


def run_driver(driver, *args, stdin=""):
    result = run_vm(driver, args=[str(arg) for arg in args], cwd=ROOT, env=vm_environment(HERMETIC_ENVIRONMENT),
                    stdin=stdin, timeout=scaled(900))
    assert result.code == 0, result.stderr
    return result.stdout.splitlines()


@pytest.fixture(scope="module")
def entries(driver, tmp_path_factory):
    """The program and the entries of its modules: std/regex, lib and the root among them."""
    folder = tmp_path_factory.mktemp("program")
    (folder / "tiny.agc").write_text(TINY, encoding="utf-8")
    (folder / "lib.agc").write_text(LIB, encoding="utf-8")
    (folder / "root.agc").write_text(ROOT_TEXT, encoding="utf-8")
    out = folder / "entries"
    out.mkdir()
    run_driver(driver, "write", "stdlib", folder / "root.agc", out)
    return folder / "root.agc", {int(path.name): path.read_bytes() for path in out.iterdir()}


def own_entries(entries):
    return {at: data for at, data in entries[1].items() if held_of(data)["facts"]["key"].endswith((
        "root.agc", "lib.agc"))}


def cut(data):
    """The head, the sizes and the three pieces of an entry."""
    lines = data.split(b"\n", 3)
    sizes = [int(word) for word in lines[2].split()[1:4]]
    body = lines[3]
    return lines[:3], [body[:sizes[0]], body[sizes[0]:sizes[0] + sizes[1]], body[sizes[0] + sizes[1]:]]


def held_of(data):
    return json.loads(cut(data)[1][0])


def signed(data, held=None, code=None, spans=None):
    """The entry with other pieces, and a head that is right for them."""
    lines, pieces = cut(data)
    if held is not None:
        facts = json.dumps(held, ensure_ascii=False, separators=(",", ":"))
        pieces[0] = facts.replace(json.dumps(DEEP), DEEP_TYPE).encode()
    pieces[1] = pieces[1] if code is None else code
    pieces[2] = pieces[2] if spans is None else spans
    body = b"".join(pieces)
    sizes = " ".join(str(len(piece)) for piece in pieces)
    return b"\n".join(lines[:2] + [b"sizes %s %s" % (sizes.encode(), hashlib.sha256(body).hexdigest().encode()), body])


def answers(driver, entries, tmp_path, cases):
    """What the driver says of each (number of the module, bytes)."""
    lines = []
    for number, (at, data) in enumerate(cases):
        path = tmp_path / ("case-%d" % number)
        path.write_bytes(data)
        lines.append("%d %s\n" % (at, path))
    found = run_driver(driver, "join", "stdlib", entries[0], stdin="".join(lines))
    assert len(found) == len(cases)
    return found


def test_the_entries_of_a_program_give_it_again_and_the_same_entries(driver, entries):
    roots = [entries[0]] + [path for name, path in fixture_roots(FIXTURES / "frontend" / "lower").items()
                            if name in ("default-params-modules", "constants-imported", "json", "closures", "case")]
    roots.append(FIXTURES / "vm" / "block-tail-if.agc")
    lines = run_driver(driver, "round", "stdlib", *roots)
    assert [line.rsplit(" ", 1)[1] for line in lines] == ["same"] * len(roots), lines


@pytest.mark.slow
def test_the_entries_of_every_program_give_it_again(driver):
    roots = ["compiler/front_end.agc"] + sorted(
        path.relative_to(ROOT).as_posix() for folder in ("examples", "tests/fixtures/vm", "tests/std")
        for path in (ROOT / folder).glob("*.agc"))
    lines = run_driver(driver, "round", "stdlib", *roots)
    wrong = [line for line in lines if not line.endswith((" same", " refused: not linked", " refused: not checked"))]
    assert not wrong
    assert sum(line.endswith(" same") for line in lines) > 200


def test_a_module_that_gives_no_code_and_one_with_many_files(driver, tmp_path):
    # The program has none of the files of `lib.agc` and `opts.agc`, whose spans are in the constants that nothing reads.
    (tmp_path / "lib.agc").write_text("ONE = [1]\n", encoding="utf-8")
    (tmp_path / "opts.agc").write_text("struct Opts\n  n: Int = 1\nend\n", encoding="utf-8")
    (tmp_path / "unread.agc").write_text('''import Lib from "lib"
import Opts from "opts"

OTHER = Opts.Opts()

def main() -> Void
  puts(1)
end

def other() -> Int
  one = Lib.ONE
  one[0] + OTHER.n
end
''', encoding="utf-8")
    roots = [tmp_path / "unread.agc"]
    # The default of a parameter is lowered where the function is called, with the spans of its own file.
    for number in range(256):
        (tmp_path / ("m%d.agc" % number)).write_text("def f(n: Int = 1) -> Int = n\n", encoding="utf-8")
    for count in (255, 256):
        imports = "".join('import M%d from "m%d"\n' % (number, number) for number in range(count))
        calls = "".join("  puts(M%d.f())\n" % number for number in range(count))
        roots.append(tmp_path / ("root%d.agc" % count))
        roots[-1].write_text(imports + "\ndef main() -> Void\n" + calls + "end\n", encoding="utf-8")
    lines = [line.split(" ", 1)[1] for line in run_driver(driver, "round", "stdlib", *roots)]
    assert lines == ["same", "same", "refused: the entry of a module is refused: the files"]


def test_the_writer_refuses_units_that_are_not_in_their_place(driver, tmp_path):
    (tmp_path / "pair.agc").write_text("AA = [1]\nBB = [2]\n\ndef main() -> Void\n"
                                       "  puts(AA.concat(BB).flat_map { |n: Int| [n] })\nend\n", encoding="utf-8")
    lines = run_driver(driver, "pairs", "stdlib", tmp_path / "pair.agc")
    assert lines == ["not joined: the units are not those of the program"] * 4


def test_a_line_that_is_no_character_gives_no_entry(driver, tmp_path):
    roots = []
    for lines in (55_290, 55_400, 57_400):
        path = tmp_path / ("lines-%d.agc" % lines)
        path.write_text("\n" * lines + "def main() -> Void\n  puts(1)\nend\n", encoding="utf-8")
        roots.append(path)
    answers_of = [line.split(" ", 1)[1].split(":")[0] for line in run_driver(driver, "round", "stdlib", *roots)]
    assert answers_of == ["same", "refused", "same"]


def test_a_cut_a_flipped_and_a_foreign_entry_are_refused(driver, entries, tmp_path):
    draw = random.Random(1)
    cases = []
    for at, data in own_entries(entries).items():
        head = len(b"\n".join(cut(data)[0])) + 1
        cuts = [0, 1, head - 1, head, head + 1, len(data) - 1] + draw.sample(range(len(data)), 30)
        flips = list(range(0, head, 3)) + draw.sample(range(head, len(data)), 60)
        cases += [(at, data[:size]) for size in cuts]
        cases += [(at, data[:place] + bytes([data[place] ^ (1 << draw.randrange(8))]) + data[place + 1:])
                  for place in flips]
        cases += [(at, data + b"x"), (at, data + data), (at, b"\0" * len(data))]
        cases += [(at, other) for number, other in entries[1].items() if number != at]
        for word in (b"-1", b"99999999999999999999", b"9223372036854775807", b"", b"x"):
            cases.append((at, re.sub(rb"sizes \d+", b"sizes " + word, data, count=1)))
    found = answers(driver, entries, tmp_path, cases)
    assert [line for line in found if not line.startswith("refused: ")] == []


def test_the_reader_refuses_each_wrong_fact_of_an_entry_with_a_right_digest(driver, entries, tmp_path):
    at, data = next((at, data) for at, data in own_entries(entries).items()
                    if held_of(data)["facts"]["key"].endswith("lib.agc"))
    held = held_of(data)
    code, spans = cut(data)[1][1:]
    assert held.keys() == KEYS
    function = next(n for n, fn in enumerate(held["code"]["functions"]) if len(fn["holes"]) > 4)
    values = held["code"]["values"]
    named = next(n for n, value in enumerate(values) if value["tag"] == "Number")
    cases = {"unchanged": (at, signed(data))}

    def change(name, edit):
        changed = copy.deepcopy(held)
        edit(changed)
        assert name not in cases
        cases[name] = (at, signed(data, held=changed))

    def of_function(field, value):
        change("%s %r" % (field, value), lambda new: new["code"]["functions"][function].update({field: value}))

    old = held["code"]["functions"][function]
    for field in ("params", "captures", "slots"):
        of_function(field, -1)
        of_function(field, 65536)
    of_function("size", old["size"] + 8)
    of_function("size", -8)
    of_function("size", 2 ** 62)
    of_function("own", -1)
    of_function("own", 2 ** 62)
    of_function("name", "")
    of_function("name", "other")
    of_function("refs", old["refs"][:-1])
    of_function("refs", [-1] + old["refs"][1:])
    of_function("refs", [2 ** 62] + old["refs"][1:])
    of_function("holes", old["holes"][:-1])
    for place, value in ((-4, 0), (0, 0), (2, 0), (7, 0), (2 ** 62, 0), (old["size"], 0), (old["holes"][0], -1),
                         (old["holes"][0], len(values)), (old["holes"][0], 2 ** 62)):
        of_function("holes", [place, value] + old["holes"][2:])
    of_function("holes", old["holes"][:2] + old["holes"])
    change("a value of an unknown kind", lambda new: values_of(new).__setitem__(0, {"tag": "Other", "values": []}))
    change("a value that nothing uses", lambda new: values_of(new).append(values[0]))
    change("a value less", lambda new: values_of(new).pop())
    for wrong in (["", 0], [None, 0], ["x", 0, 0]):
        change("a name %r" % wrong, lambda new: values_of(new)[named].update(
            values=[{"tag": "Function", "values": [wrong[0]]}] + wrong[1:]))
    for added in (-1, 1, 2 ** 62):
        change("a block %d" % added, lambda new: values_of(new)[named].update(
            values=[{"tag": "Block", "values": []}, added + 10 ** 6 * (added > 0)]))
    change("a type", lambda new: values_of(new).__setitem__(0, {
        "tag": "Constant", "values": [{"tag": "Type", "values": [{"tag": "Int", "values": []}]}]}))
    change("a deep type of a value", lambda new: values_of(new).__setitem__(named, {
        "tag": "Number", "values": [{"tag": "TypeConst", "values": [DEEP]}, 0]}))
    for field in ("targets", "constant_targets"):
        change("a deep type of the %s" % field, lambda new: new["facts"][field].append(DEEP))
    literal = next(n for n, constant in enumerate(held["facts"]["constants"]) if constant.get("literal"))
    change("a type as a literal", lambda new: new["facts"]["constants"][literal].update(
        literal={"tag": "Type", "values": [{"tag": "Int", "values": []}]}))
    change("two constants with one name", lambda new: new["facts"]["constants"].append(
        new["facts"]["constants"][literal]))
    starts = held["code"]["starts"]
    for name, wrong in (("no", []), ("first", [1] + starts[1:]), ("down", [0, 2 ** 62] + starts[2:]),
                        ("more", starts[:-1] + [10 ** 9]), ("fewer", starts[:-1])):
        change("starts %s" % name, lambda new: new["code"].update(starts=wrong))
    for wrong in ([-1], [0, 0], [2, 1], [len(starts)], [2 ** 62]):
        change("shared %r" % wrong, lambda new: new["code"].update(shared=wrong))
    for wrong in ([], held["files"] * 2, ["nowhere"] + held["files"][1:], held["files"] + ["more"],
                  held["files"] + ["more %d" % more for more in range(70_000)]):
        change("files %d %s" % (len(wrong), wrong[:2]), lambda new: new.update(files=wrong))
    change("a constant less", lambda new: new["constants"].pop())
    change("constants in another order", lambda new: new["constants"].reverse())
    change("a signature of no function", lambda new: new["signatures"][0].update(name="nowhere"))
    change("a function of the facts", lambda new: new["facts"]["functions"].reverse())
    change("a fact less", lambda new: new["facts"].pop("aliases"))
    change("a fact more", lambda new: new["facts"].update(more=1))
    change("a fact of another type", lambda new: new["facts"].update(used=1))
    cases["no JSON"] = (at, signed(data, held=[]))
    cases["less code"] = (at, signed(data, code=code[:-8]))
    cases["more code"] = (at, signed(data, code=code + bytes(8)))
    for name, wrong in (("cut", spans[:-1]), ("a number less", spans[:-4]), ("a span less", spans[:-20]),
                        ("a span more", spans + spans[:20]), ("no mark", spans[4:] + spans[:4]),
                        ("two marks", spans[:4] + spans[:4] + spans[8:]), ("a zero", spans[:4] + bytes(4) + spans[8:]),
                        ("an unknown mark", b"\xff\xff\x10\0" + spans[4:]),
                        ("no character", b"\xff\xff\xff\xff" + spans[4:]),
                        ("a surrogate", spans[:4] + b"\0\xd8\0\0" + spans[8:])):
        cases["spans: " + name] = (at, signed(data, spans=wrong))
    root, data = next((at, data) for at, data in own_entries(entries).items()
                      if held_of(data)["facts"]["key"].endswith("root.agc"))
    text = json.dumps(held_of(data))
    for wrong in ("999999", "-1", "x"):
        cases["the id of a regex: " + wrong] = (root, signed(data, held=json.loads(
            re.sub(r"::regex#\d+", "::regex#" + wrong, text))))
    found = dict(zip(cases, answers(driver, entries, tmp_path, list(cases.values()))))
    assert found.pop("unchanged") == "same"
    assert {name: line for name, line in found.items() if not line.startswith("refused: ")} == {}


def values_of(held):
    return held["code"]["values"]


def damaged(draw, value):
    """The JSON value with one part of it changed, dropped, doubled or swapped."""
    if isinstance(value, dict) and value:
        key = draw.choice(sorted(value))
        return {**value, key: damaged(draw, value[key])}
    if isinstance(value, list) and value and draw.random() < 0.8:
        at = draw.randrange(len(value))
        change = draw.randrange(4)
        if change == 0:
            return value[:at] + value[at + 1:]
        if change == 1:
            return value[:at] + [value[at]] + value[at:]
        if change == 2:
            other = draw.randrange(len(value))
            swapped = list(value)
            swapped[at], swapped[other] = value[other], value[at]
            return swapped
        return value[:at] + [damaged(draw, value[at])] + value[at + 1:]
    if isinstance(value, bool) or not isinstance(value, int):
        return draw.choice(["", "x", 0, None, [], {}, True])
    return draw.choice([value + 1, value - 1, -1, 0, 2 ** 16, 2 ** 31, 2 ** 63 - 1, -2 ** 63, 2 ** 64, 0.5])


def random_damage(entries, seed, count):
    draw = random.Random(seed)
    cases = []
    for _ in range(count):
        at = draw.choice(sorted(own_entries(entries)))
        data = entries[1][at]
        held, code, spans = held_of(data), *cut(data)[1][1:]
        kind = draw.randrange(4)
        if kind == 0:
            place = draw.randrange(len(code))
            code = code[:place] + bytes([draw.randrange(256)]) + code[place + 1:]
        elif kind == 1:
            place = draw.randrange(len(spans))
            spans = spans[:place] + bytes([draw.randrange(256)]) + spans[place + 1:]
        else:
            held = damaged(draw, held)
        cases.append((at, signed(data, held=held, code=code, spans=spans)))
    return cases


def assert_no_damage_halts(driver, entries, tmp_path, cases):
    # With a right digest a change can also give another program, which this reader cannot know: it is no signature.
    found = answers(driver, entries, tmp_path, cases)
    assert {line.split(":")[0] for line in found} <= {"refused", "not joined", "same", "ANOTHER"}
    assert sum(line.startswith("refused") for line in found) > len(found) / 3


def test_no_damage_under_a_right_digest_halts_the_reader(driver, entries, tmp_path):
    assert_no_damage_halts(driver, entries, tmp_path, random_damage(entries, 2, 300))


@pytest.mark.slow
def test_no_damage_under_a_right_digest_halts_the_reader_in_many_cases(driver, entries, tmp_path):
    for seed in range(3, 13):
        assert_no_damage_halts(driver, entries, tmp_path, random_damage(entries, seed, 2000))


def shape_of(value, path, out):
    if isinstance(value, dict) and value.keys() == {"tag", "values"}:
        out.add("%s %s/%d" % (path, value["tag"], len(value["values"])))
        for at, item in enumerate(value["values"]):
            shape_of(item, "%s.%s.%d" % (path, value["tag"], at), out)
    elif isinstance(value, dict) and not path.endswith("aliases"):
        out.add("%s {%s}" % (path, ",".join(value)))
        for key, item in value.items():
            shape_of(item, "%s.%s" % (path, key), out)
    elif isinstance(value, list):
        for item in value:
            shape_of(item, path + "[]", out)
    else:
        out.add("%s %s" % (path, type(value).__name__))
    return out


def test_another_shape_of_the_entry_has_another_format(entries):
    """An entry of another format must not be read. When this fails, raise FORMAT of module_entry.agc and write its new
    number and the new values here. The version of the bytecode format is in the head, so it needs no new number, and
    neither does a module that now lowers to other code: write only the new values then."""
    source = (ROOT / "compiler" / "bytecode" / "module_entry.agc").read_text(encoding="utf-8")
    tables = (ROOT / "compiler" / "bytecode" / "bytecode_tables.agc").read_text(encoding="utf-8")
    format_number = re.search(r"^FORMAT = (\d+)$", source, re.MULTILINE).group(1)
    bytecode = re.search(r"^FORMAT_VERSION = (\d+)$", tables, re.MULTILINE).group(1)
    shape = set()
    for data in own_entries(entries).values():
        assert data.startswith(("agentica-module %s %s\n" % (format_number, bytecode)).encode())
        shape_of(held_of(data), "", shape)
    digest = hashlib.sha256("\n".join(sorted(shape)).encode()).hexdigest()[:16]
    tiny = next(data for data in entries[1].values() if held_of(data)["facts"]["key"].endswith("tiny.agc"))
    pieces = hashlib.sha256(b"".join(cut(tiny)[1][1:])).hexdigest()[:16]
    assert (format_number, digest, pieces) == ("3", "1ca3d8dbea6b8845", "4e5077d0a23203ac")
