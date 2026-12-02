"""The compiler prelude: methods written in Agentica in stdlib/prelude/ (docs/vm/03-ir-and-bytecode.md §4.7).

Three checks cover the table and source files, avoid quadratic builtin use, and
compare prelude behavior against Python peers on random lists and strings.
"""
import itertools
import json
import math
import random
import re

from tests.agentica_test import ROOT, cli, run

PRELUDE = ROOT / "stdlib" / "prelude"
TABLE = (ROOT / "compiler" / "catalog" / "prelude_data.agc").read_text(encoding="utf-8")
SLOW_IN_A_LOOP = re.compile(r"\.(concat|take|drop|reverse|sort|sort_by|keys|values)\b")
LOOP_START = re.compile(r"^(\s*)(for|while)\b")


def table_functions() -> set[tuple[str, str]]:
    """Return (file stem, function name) pairs from compiler/catalog/prelude_data.agc rows."""
    found = set()
    row = re.compile(
        r'Model\.PreludeRow\((?:(?!Model\.PreludeRow\().)*?'
        r'module: "([a-z]+)".*?bodies: (\{[^}]*\})',
        flags=re.DOTALL,
    )
    for module, bodies in row.findall(TABLE):
        for name in re.findall(r': "([a-z_]+)"', bodies):
            found.add((module, name))
    return found


def declared_functions():
    """Return (file stem, function name) pairs from stdlib/prelude/ source files."""
    found = set()
    for path in sorted(PRELUDE.glob("*.agc")):
        for name in re.findall(r"^def ([a-z_]+)\(", path.read_text(encoding="utf-8"), flags=re.MULTILINE):
            found.add((path.stem, name))
    return found


def slow_calls(text):
    """List O(n) builtin calls inside loops or blocks, with source line numbers."""
    found = []
    inside = None
    for number, line in enumerate(text.splitlines(), 1):
        stripped = line.strip()
        if not stripped or stripped.startswith("#"):
            continue
        indent = len(line) - len(line.lstrip())
        if inside is not None and indent <= inside:
            inside = None
        start = LOOP_START.match(line)
        if inside is None and start:
            inside = len(start.group(1))
            continue
        in_block = re.search(r"\bdo\b", line) is not None
        if (inside is not None or in_block) and SLOW_IN_A_LOOP.search(line):
            found.append("%d: %s" % (number, stripped))
    return found


def literal(value):
    if isinstance(value, str):
        return '"%s"' % value
    if isinstance(value, float):
        return "nan" if value != value else repr(value)
    return str(value)


def show(value):
    """Format values as Agentica's to_s does for the cases used by these peers."""
    if isinstance(value, str):
        return '"%s"' % value
    if isinstance(value, bool):
        return str(value).lower()
    if isinstance(value, float):
        return "+nan.0" if value != value else repr(value)
    if isinstance(value, dict):
        return "{" + ", ".join("%s: %s" % (show(key), show(item)) for key, item in value.items()) + "}"
    if isinstance(value, list):
        return "[" + ", ".join(show(item) for item in value) + "]"
    if isinstance(value, tuple):
        if value[0] == "none":
            return "none"
        if value[0] in ("ok", "some"):
            return "%s(%s)" % (value[0], show(value[1]))
        return 'error("%s")' % value[1]
    return str(value)


def pick(keys, wins):
    """Select the first index that wins; NaN wins only when every key is NaN."""
    if not keys:
        return ("none",)
    best = 0
    for index in range(1, len(keys)):
        key = keys[index]
        if key == key and (keys[best] != keys[best] or wins(key, keys[best])):
            best = index
    return ("some", best)


def first_index(items, test):
    return next((("some", at) for at, item in enumerate(items) if test(item)), ("none",))


def peer_lines(numbers, words, floats, names):
    """Compute the output of peer_program() independently with plain Python."""
    lines = []
    found = next((n for n in numbers if n % 5 == 0), None)
    lines.append(show(("ok", found) if found is not None else ("error", "not found")))
    lines.append(show([x for n in numbers for x in (n, -n)]))
    lines.append(show([[n for n in numbers if n % 2 == 0], [n for n in numbers if n % 2 != 0]]))
    prefix = 0
    while prefix < len(numbers) and numbers[prefix] < 5:
        prefix += 1
    lines.append(show(numbers[:prefix]))
    lines.append(show(numbers[prefix:]))
    for size in (1, 3):
        lines.append(show([numbers[at:at + size] for at in range(0, len(numbers), size)]))
    groups = {}
    # Agentica's % truncates toward zero, as in C; Python's % would give -5 % 3 == 1.
    for number in numbers:
        groups.setdefault(int(math.fmod(number, 3)), []).append(number)
    lines.append(show(groups))
    counts = {}
    for word in words:
        counts[word] = counts.get(word, 0) + 1
    lines.append(show(counts))
    lines.append(show(list(dict.fromkeys(words))))
    lines.append(show(sum(numbers)))
    total = 0.0
    for number in floats:
        total += number
    lines.append(show(total))
    # any(==) and not `in`: `in` takes identity first, so it would find a NaN that == never finds.
    lines.append(show(any(n == 5 for n in numbers)))
    lines.append(show(any(w == "a" for w in words)))
    lines.append(show(any(x == 1.5 for x in floats)))
    lines.append(show(any(x == float("nan") for x in floats)))
    lines.append(show(any(n > 5 for n in numbers)))
    lines.append(show(any([n, -n] == [5, -5] for n in numbers)))
    # The first index whose item == the value (or passes the test), by == as above; none when no item does.
    lines.append(show(first_index(numbers, lambda n: n == 5)))
    lines.append(show(first_index(words, lambda w: w == "a")))
    lines.append(show(first_index(floats, lambda x: x == 1.5)))
    lines.append(show(first_index(floats, lambda x: x == float("nan"))))
    lines.append(show(first_index(numbers, lambda n: n > 5)))
    lines.append(show(sum(1 for n in numbers if n > 5)))
    # Python's string order is Unicode code-point order, as are compare and sort.
    for keys in (numbers, floats, names):
        lines.append(show(pick(keys, lambda a, b: a < b)))
        lines.append(show(pick(keys, lambda a, b: a > b)))
    return lines


def peer_program(numbers, words, floats, names):
    """Build one Agentica program whose output is checked against peer_lines()."""
    minmax = "\n".join(
        "  puts((0...%s.size).to_a.%s { |i| %s[i] }.to_s)" % (name, method, name)
        for name in ("numbers", "floats", "names")
        for method in ("min_by", "max_by")
    )
    return """\
def main() -> Void
  nan = Float.from_bits(9221120237041090560)
  numbers: List[Int] = [{numbers}]
  words: List[String] = [{words}]
  floats: List[Float] = [{floats}]
  names: List[String] = [{names}]
  puts(numbers.find {{ |n| n % 5 == 0 }}.to_s)
  puts(numbers.flat_map {{ |n| [n, -n] }}.to_s)
  puts(numbers.partition {{ |n| n % 2 == 0 }}.to_s)
  puts(numbers.take_while {{ |n| n < 5 }}.to_s)
  puts(numbers.drop_while {{ |n| n < 5 }}.to_s)
  puts(numbers.each_slice(1).to_s)
  puts(numbers.each_slice(3).to_s)
  puts(numbers.group_by {{ |n| n % 3 }}.to_s)
  puts(words.tally.to_s)
  puts(words.uniq.to_s)
  puts(numbers.sum.to_s)
  puts(floats.sum.to_s)
  puts(numbers.include?(5).to_s)
  puts(words.member?("a").to_s)
  puts(floats.include?(1.5).to_s)
  puts(floats.include?(nan).to_s)
  puts(numbers.map {{ |n| n > 5 }}.include?(true).to_s)
  puts(numbers.map {{ |n| [n, -n] }}.member?([5, -5]).to_s)
  puts(numbers.index(5).to_s)
  puts(words.index("a").to_s)
  puts(floats.index(1.5).to_s)
  puts(floats.index(nan).to_s)
  puts(numbers.find_index {{ |n| n > 5 }}.to_s)
  puts(numbers.count {{ |n| n > 5 }}.to_s)
{minmax}
end
""".format(
        numbers=", ".join(map(literal, numbers)),
        words=", ".join(map(literal, words)),
        floats=", ".join(map(literal, floats)),
        names=", ".join(map(literal, names)),
        minmax=minmax,
    )


def test_table_and_files_name_same_functions():
    table = table_functions()
    assert len(table) > 15
    assert table == declared_functions()


def test_no_function_calls_slow_builtin_in_loop_or_block():
    for path in sorted(PRELUDE.glob("*.agc")):
        assert slow_calls(path.read_text(encoding="utf-8")) == [], path.name


def test_check_finds_slow_calls():
    text = """\
def f(list: List[Int]) -> Int
  for _ in list
    list = list.drop(1)
  end
  return 0
end
"""
    assert slow_calls(text) == ["3: list = list.drop(1)"]
    block = """\
def f(m: Map[Int, Int]) -> Void
  keys = m.keys
  m.each do |k| k.take(1) end
end
"""
    assert slow_calls(block) == ["3: m.each do |k| k.take(1) end"]


def test_methods_agree_with_python_peer_on_random_lists(tmp_path):
    random.seed(2518)
    alphabet = ["a", "b", "ab", "\u00e9", "z", "\u65e5\u672c", "A", "\U0001f600", "", "aa"]
    for case in range(8):
        numbers = [random.randint(-6, 12) for _ in range(random.choice([0, 1, 2, 7, 11]))]
        words = [random.choice(alphabet[:6]) for _ in range(random.choice([0, 3, 9]))]
        floats = [random.choice([0.5, 1.5, -2.0, 2.0, float("nan")]) for _ in range(random.choice([0, 1, 4, 6]))]
        names = [random.choice(alphabet) for _ in range(random.choice([0, 1, 5, 8]))]
        path = tmp_path / ("case%d.agc" % case)
        text = peer_program(numbers, words, floats, names)
        path.write_text(text, encoding="utf-8")
        result = run(cli() + [str(path)])
        assert result.code == 0, result.stderr + text
        assert result.stdout.splitlines() == peer_lines(numbers, words, floats, names), text


def optional_peer_lines(values):
    """Compute the output of optional_program() with Python, None standing for none."""
    def text(value):
        return "none" if value is None else "some(%d)" % value

    lines = []
    for value in values:
        mapped = None if value is None else value * 3
        result = 'error("missing")' if value is None else "ok(%d)" % value
        parts = [text(value), str(-1 if value is None else value), text(mapped), str(value is not None).lower(),
                 str(value is None).lower(), result, str(value == 4).lower(), "[]" if value is None else "[%d]" % value]
        lines.append(" ".join(parts))
    return lines


def optional_program(values):
    """Build one Agentica program of the Optional methods whose output is checked against optional_peer_lines()."""
    items = ", ".join("none" if value is None else "some(%d)" % value for value in values)
    return """\
def main() -> Void
  values: List[Optional[Int]] = [{items}]
  for value in values
    mapped = value.map do |n| n * 3 end
    result = value.to_result("missing")
    parts = [value.to_s, value.unwrap_or(-1).to_s, mapped.to_s, value.some?.to_s, value.none?.to_s, result.to_s]
    puts(parts.push((value == some(4)).to_s).push(value.to_a.to_s).join(" "))
  end
end
""".format(items=items)


def test_optional_methods_agree_with_python_peer(tmp_path):
    random.seed(831)
    for case in range(4):
        values = [random.choice([None, random.randint(-3, 9)]) for _ in range(random.choice([1, 5, 12]))]
        path = tmp_path / ("optional%d.agc" % case)
        text = optional_program(values)
        path.write_text(text, encoding="utf-8")
        result = run(cli() + [str(path)])
        assert result.code == 0, result.stderr + text
        assert result.stdout.splitlines() == optional_peer_lines(values), text


def range_peer_lines(ranges):
    """Compute the output of range_program() with Python: (start, end, inclusive) is start..end or start...end."""
    lines = []
    for start, end, inclusive in ranges:
        values = list(range(start, end + 1 if inclusive else end))
        total = 7
        for value in values:
            total = total * 2 + value
        groups = {}
        for value in values:
            groups.setdefault(int(math.fmod(value, 3)), []).append(value)
        prefix = next((at for at, value in enumerate(values) if value >= 4), len(values))
        found = next((value for value in values if value > 3), None)
        closest = pick([abs(value - 2) for value in values], lambda a, b: a < b)
        lines += [
            show([value * value for value in values]),
            show([value for value in values if math.fmod(value, 3) == 0]),
            show([part for value in values for part in (value, -value)]),
            show(total),
            show(sum(values)),
            show(("some", values[0]) if values else ("none",)),
            show(("some", values[-1]) if values else ("none",)),
            show(("some", values[closest[1]]) if values else ("none",)),
            show(("ok", found) if found is not None else ("error", "not found")),
            show(first_index(values, lambda value: value == 5)),
            show(any(value > 5 for value in values)),
            show(all(value < 9 for value in values)),
            show([values[at:at + 3] for at in range(0, len(values), 3)]),
            show([[value for value in values if value % 2 == 0], [value for value in values if value % 2 != 0]]),
            show(groups),
            show(values[:prefix]),
            show(values[prefix:]),
        ]
    return lines


def range_program(ranges):
    """Build one Agentica program of the Range methods whose output is checked against range_peer_lines()."""
    items = ", ".join("%d%s%d" % (start, ".." if inclusive else "...", end) for start, end, inclusive in ranges)
    return """\
def main() -> Void
  for r in [{items}]
    puts(r.map {{ |n| n * n }}.to_s)
    puts(r.select {{ |n| n % 3 == 0 }}.to_s)
    puts(r.flat_map {{ |n| [n, -n] }}.to_s)
    folded = r.reduce(7) do |total, n| total * 2 + n end
    puts(folded.to_s)
    puts(r.sum.to_s)
    puts(r.min.to_s)
    puts(r.max.to_s)
    puts(r.min_by {{ |n| (n - 2).abs }}.to_s)
    puts(r.find {{ |n| n > 3 }}.to_s)
    puts(r.find_index {{ |n| n == 5 }}.to_s)
    puts(r.any? {{ |n| n > 5 }}.to_s)
    puts(r.all? {{ |n| n < 9 }}.to_s)
    puts(r.each_slice(3).to_s)
    puts(r.partition {{ |n| n % 2 == 0 }}.to_s)
    puts(r.group_by {{ |n| n % 3 }}.to_s)
    puts(r.take_while {{ |n| n < 4 }}.to_s)
    puts(r.drop_while {{ |n| n < 4 }}.to_s)
  end
end
""".format(items=items)


def test_range_methods_agree_with_python_peer(tmp_path):
    random.seed(1369)
    for case in range(4):
        ranges = [(random.randint(-6, 6), random.randint(-6, 12), random.choice([True, False])) for _ in range(5)]
        path = tmp_path / ("range%d.agc" % case)
        text = range_program(ranges)
        path.write_text(text, encoding="utf-8")
        result = run(cli() + [str(path)])
        assert result.code == 0, result.stderr + text
        assert result.stdout.splitlines() == range_peer_lines(ranges), text


def slices(items, n):
    """Python peer of Lazy.each_slice: groups of n items, the last one shorter."""
    group = []
    for item in items:
        group.append(item)
        if len(group) == n:
            yield group
            group = []
    if group:
        yield group


def windows(items, n):
    """Python peer of Lazy.each_cons: every run of n neighbours."""
    window = []
    for item in items:
        window = (window + [item])[-n:]
        if len(window) == n:
            yield list(window)


def lazy_peer_lines(numbers, size, count):
    """Compute the output of lazy_peer_program() with Python generators, one item at a time like the VM."""
    def naturals():
        n = 1
        while True:
            yield n
            n += 1

    def chunks(items):
        group = []
        for item in items:
            if group and item != group[-1] + 1:
                yield group
                group = []
            group.append(item)
        if group:
            yield group

    doubled = [n * 2 for n in numbers]
    kept = [n for n in numbers if n % 3 != 0]
    lines = [
        show(("ok", doubled)),
        show(("ok", list(itertools.islice((n for n in naturals() if n % 7 == 3), count)))),
        show(("ok", list(slices(iter(numbers), size)))),
        show(("ok", list(windows(iter(numbers), size)))),
        show(("ok", list(chunks(iter(numbers))))),
        show(("ok", [n * i for i, n in enumerate(kept)])),
        show(("ok", list(itertools.islice((x for n in numbers for x in (n, -n)), count)))),
        show(("ok", list(itertools.dropwhile(lambda n: n < 5, numbers[count:])))),
        show(("ok", list(itertools.takewhile(lambda n: n < 5, numbers)))),
        show(("ok", sum(numbers))),
    ]
    found = next((n for n in numbers if n > 9), None)
    lines.append(show(("ok", found) if found is not None else ("error", "not found")))
    return lines


def lazy_peer_program(numbers, size, count):
    """Build one Agentica program of Lazy pipelines whose output is checked against lazy_peer_lines()."""
    return """\
def main() -> Void
  numbers: List[Int] = [{numbers}]
  puts(numbers.lazy.map {{ |n| n * 2 }}.to_a.to_s)
  naturals = Lazy.produce(1) do |n| n + 1 end
  puts(naturals.filter {{ |n| n % 7 == 3 }}.first({count}).to_s)
  puts(numbers.lazy.each_slice({size}).to_a.to_s)
  puts(numbers.lazy.each_cons({size}).to_a.to_s)
  puts(numbers.lazy.chunk_while {{ |a, b| b == a + 1 }}.to_a.to_s)
  puts(numbers.lazy.filter {{ |n| n % 3 != 0 }}.with_index {{ |n, i| n * i }}.to_a.to_s)
  puts(numbers.lazy.flat_map {{ |n| [n, -n] }}.take({count}).to_a.to_s)
  puts(numbers.lazy.drop({count}).drop_while {{ |n| n < 5 }}.to_a.to_s)
  puts(numbers.lazy.take_while {{ |n| n < 5 }}.to_a.to_s)
  summed = numbers.lazy.reduce(0) do |total, n| total + n end
  puts(summed.to_s)
  puts(numbers.lazy.find {{ |n| n > 9 }}.to_s)
end
""".format(numbers=", ".join(map(literal, numbers)), size=size, count=count)


def test_lazy_agrees_with_python_generators_on_random_lists(tmp_path):
    random.seed(1727)
    for case in range(6):
        numbers = [random.randint(-6, 12) for _ in range(random.choice([0, 1, 2, 7, 11]))]
        size = random.choice([1, 2, 3, 5])
        count = random.choice([0, 1, 3, 8])
        path = tmp_path / ("lazy%d.agc" % case)
        text = lazy_peer_program(numbers, size, count)
        path.write_text(text, encoding="utf-8")
        result = run(cli() + [str(path)])
        assert result.code == 0, result.stderr + text
        assert result.stdout.splitlines() == lazy_peer_lines(numbers, size, count), text


def composed_peer_lines(numbers, size, count):
    """Expected output of composed_peer_program(): two or three steps in a row, as Python generators."""
    def chunks(items):
        group = []
        for item in items:
            if group and item < group[-1]:
                yield group
                group = []
            group.append(item)
        if group:
            yield group

    take = itertools.islice
    return [
        show(("ok", list(slices(itertools.takewhile(lambda n: n < 9, numbers), size)))),
        show(("ok", list(take(slices(iter(numbers), size), count)))),
        show(("ok", list(windows((x for n in numbers for x in (n, n + 1)), size)))),
        show(("ok", list(chunks(take(numbers, count))))),
        show(("ok", list(take(windows(slices(iter(numbers), 2), 2), count)))),
    ]


def composed_peer_program(numbers, size, count):
    """Build one Agentica program of composed Lazy steps, checked against composed_peer_lines()."""
    return """\
def main() -> Void
  numbers: List[Int] = [{numbers}]
  puts(numbers.lazy.take_while {{ |n| n < 9 }}.each_slice({size}).to_a.to_s)
  puts(numbers.lazy.each_slice({size}).take({count}).to_a.to_s)
  puts(numbers.lazy.flat_map {{ |n| [n, n + 1] }}.each_cons({size}).to_a.to_s)
  puts(numbers.lazy.take({count}).chunk_while {{ |a, b| b >= a }}.to_a.to_s)
  puts(numbers.lazy.each_slice(2).each_cons(2).first({count}).to_s)
end
""".format(numbers=", ".join(map(literal, numbers)), size=size, count=count)


def test_composed_lazy_steps_agree_with_python_generators(tmp_path):
    random.seed(4121)
    for case in range(6):
        numbers = [random.randint(-6, 12) for _ in range(random.choice([0, 1, 2, 7, 11]))]
        size = random.choice([1, 2, 3])
        count = random.choice([0, 1, 3, 8])
        path = tmp_path / ("composed%d.agc" % case)
        text = composed_peer_program(numbers, size, count)
        path.write_text(text, encoding="utf-8")
        result = run(cli() + [str(path)])
        assert result.code == 0, result.stderr + text
        assert result.stdout.splitlines() == composed_peer_lines(numbers, size, count), text


class PeerFailure(Exception):
    """A failed try in the Python peer of a Lazy block: it ends the generator chain like the VM ends the pipeline."""


def try_peer_lines(words, count, limit):
    """Expected output of try_peer_program(): each failed try is the result of its terminal."""
    def number(text):
        try:
            return int(text)
        except ValueError:
            raise PeerFailure("bad " + text) from None

    def capped(n):
        if n > limit:
            raise PeerFailure("over %d" % n)
        return n

    def outcome(compute):
        try:
            return show(("ok", compute()))
        except PeerFailure as failure:
            return show(("error", str(failure)))

    def found():
        hit = next((word for word in words if number(word) > 5), None)
        if hit is None:
            raise PeerFailure("not found")
        return hit

    return [
        outcome(lambda: [number(word) for word in words]),
        outcome(lambda: list(itertools.islice((n for n in map(number, words) if n % 2 == 0), count))),
        outcome(lambda: sum(capped(n) for n in map(number, words))),
        outcome(found),
        outcome(lambda: [number(word) * index for index, word in enumerate(words[:count])]),
    ]


def try_peer_program(words, count, limit):
    """Build one Agentica program with a try in Lazy blocks, checked against try_peer_lines()."""
    return """\
def number(text: String) -> Result[Int]
  parsed = text.to_i
  if !parsed.ok?
    return error("bad #{{text}}")
  end
  return parsed
end

def capped(n: Int) -> Result[Int]
  if n > {limit}
    return error("over #{{n}}")
  end
  return ok(n)
end

def main() -> Void
  words: List[String] = [{words}]
  puts(words.lazy.map {{ |word| try number(word) }}.to_a.to_s)
  puts(words.lazy.map {{ |word| try number(word) }}.filter {{ |n| n % 2 == 0 }}.first({count}).to_s)
  capped_sum = words.lazy.map {{ |word| try number(word) }}.reduce(0) do |sum, n| sum + try capped(n) end
  puts(capped_sum.to_s)
  puts(words.lazy.find {{ |word| try number(word) > 5 }}.to_s)
  puts(words.lazy.take({count}).with_index {{ |word, index| try number(word) * index }}.to_a.to_s)
end
""".format(words=", ".join(map(literal, words)), count=count, limit=limit)


def test_a_try_in_lazy_blocks_agrees_with_python_generators(tmp_path):
    random.seed(3313)
    for case in range(8):
        words = [random.choice(["1", "2", "-3", "7", "10", "0", "x"]) for _ in range(random.choice([0, 1, 3, 6, 9]))]
        count = random.choice([0, 1, 2, 5])
        limit = random.choice([1, 7, 100])
        path = tmp_path / ("try%d.agc" % case)
        text = try_peer_program(words, count, limit)
        path.write_text(text, encoding="utf-8")
        result = run(cli() + [str(path)])
        assert result.code == 0, result.stderr + text
        assert result.stdout.splitlines() == try_peer_lines(words, count, limit), text


def test_compare_agrees_with_python_code_point_order(tmp_path):
    random.seed(77)
    alphabet = ["a", "b", "A", "\u00e9", "z", "\u65e5", "\U0001f600", "\u00ff", "\uffff"]
    pairs = [("", ""), ("a", ""), ("ab", "abc"), ("abc", "abc"), ("\u00e9", "z"), ("\U0001f600", "\uffff")]
    for _ in range(60):
        left = "".join(random.choices(alphabet, k=random.randint(0, 3)))
        right = "".join(random.choices(alphabet, k=random.randint(0, 3)))
        pairs.append((left, right))
    comparisons = "\n".join(
        '  puts(String.compare("%s", "%s").to_s)' % pair for pair in pairs
    )
    left, right = pairs[4]
    program = """\
def main() -> Void
{comparisons}
  puts("{left}".compare("{right}").to_s)
end
""".format(comparisons=comparisons, left=left, right=right)
    path = tmp_path / "compare.agc"
    path.write_text(program, encoding="utf-8")
    result = run(cli() + [str(path)])
    assert result.code == 0, result.stderr
    order = [str((a > b) - (a < b)) for a, b in pairs]
    assert result.stdout.splitlines() == order + [order[4]]


def test_typo_of_prelude_only_builtin_has_no_hint(tmp_path):
    cases = (
        ('__fail_ar("RUNTIME-INVALID-COUNT", 1, "no")', "CHECK-UNKNOWN-NAME"),
        ('fail_arg("RUNTIME-INVALID-COUNT", 1, "no")', "CHECK-UNKNOWN-NAME"),
        ('[1]._fail_arg("RUNTIME-INVALID-COUNT", 1, "no")', "CHECK-UNKNOWN-METHOD"),
    )
    for body, code in cases:
        path = tmp_path / "typo.agc"
        program = f"""\
def main() -> Void
  {body}
end
"""
        path.write_text(program, encoding="utf-8")
        result = run(cli() + ["--json", "check", str(path)])
        assert result.code == 1, body
        found = json.loads(result.stderr)
        assert found["code"] == code, body
        assert "fail_arg" not in found.get("help", ""), body
