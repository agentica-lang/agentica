"""The comptime model (docs/grammar/06-semantics.md): a template needs the fields of every type parameter, an instance
reports no lints, may read and build the structs of its bound types, and every copy counts against one budget, through
the CLI.

Each case is checked with `--json check`: a refused program gives its code and the text its span covers; message and
help text are not asserted (AGENTS.md).
"""

from tests.spec_support import Batch, assert_rule

TICK = "struct Tick\n  n: Int\nend\n\n"
STRUCT = "struct Conn\n  id: Int\n\n  private\n\n  secret: String\nend\n\n"
OPEN = "def open() -> Conn = Conn(id: 1, secret: \"s\")\n\n"
CONN = STRUCT + OPEN


def form(head, value, start='out = ""'):
    """A template whose only comptime form, a loop over Tick, sets `out` to `value`."""
    return "def %s\n  %s\n  comptime for field in Tick.members\n    out = %s\n  end\n\n  out\nend\n\n" % (
        head, start, value)


RESULT = 'out: Result[T] = error("none")'
OWNER = STRUCT + TICK + OPEN + form("forge[T](text: String) -> Result[T]", "JSON.decode(text, T)", RESULT) \
    + form("pack[T](value: T) -> String", "Term.encode(value).unwrap!.size.to_s") \
    + form("unpack[T](text: String) -> Result[T]", "Term.decode(text.bytes, T)", RESULT) \
    + form("shape[T](value: T) -> String", "JSON.schema(T).to_s")

LIB = TICK + form("pack[T](value: T) -> String", "Term.encode(value).unwrap!.size.to_s") \
    + form("shape[T](value: T) -> String", "JSON.schema(T).to_s") \
    + form("forge[T](text: String) -> Result[T]", "JSON.decode(text, T)", RESULT)


def stranger(call, forged=False):
    """A main that makes `call` of the templates of the module that declares Conn (a Result of a Conn when forged)."""
    line = "puts(%s)" % call
    if forged:
        line = "found: Result[C.Conn] = %s\n  puts(found.ok?)" % call
    return {"main.agc": 'import C from "conn"\n\ndef main() -> Void\n  %s\nend\n' % line, "conn.agc": OWNER}


def owner(line):
    """The module that declares Conn calls a library template on it in `line`; main calls that."""
    conn = 'import L from "lib"\n\n' + CONN + "\ndef own() -> String\n  %s\nend\n" % line
    return {"main.agc": 'import C from "conn"\n\ndef main() -> Void\n  puts(C.own())\nend\n', "conn.agc": conn,
            "lib.agc": LIB}


UNUSED = """def ints[T](value: T) -> List[String]
  out: List[String] = []
  sep = ":"
  comptime for field in T.members
    comptime if field.type == Int
      out = out.push(field.name + sep + value[field].to_s)
    end
  end

  out
end
"""

HOLD = TICK + """def keep[T](value: T) -> T = value

def hold[T](value: T) -> Int
  comptime for field in Tick.members
    puts(field.name)
  end

  keep(value)
  1
end

"""

REDACT = """def redact[T](value: T) -> T
  out = value
  comptime for field in T.members
    comptime if field.name == "password"
      out = out.with(password: "***")
    end
  end

  out
end
"""


def wide(fields, loops):
    """A struct of `fields` Int fields and a main with `loops` nested comptime loops over it."""
    names = ["f%d" % index for index in range(fields)]
    struct = "struct Wide\n" + "".join("  %s: Int\n" % name for name in names) + "end\n\n"
    made = "  w = Wide(%s)\n  total = 0\n" % ", ".join("%s: 1" % name for name in names)
    letters = "abcd"[:loops]
    body = ""
    for depth, letter in enumerate(letters):
        body += "  " * (depth + 1) + "comptime for %s in Wide.members\n" % letter
    body += "  " * (loops + 1) + "total += %s\n" % " + ".join("w[%s]" % letter for letter in letters)
    for depth in reversed(range(loops)):
        body += "  " * (depth + 1) + "end\n"
    return struct + "def main() -> Void\n" + made + body + "\n  puts(total)\nend\n"


def store(line):
    """A template whose comptime body, copied for each field of User, holds `line`."""
    return ("struct User\n  name: String\n  age: Int\nend\n\n"
            "def save(text: String) -> Result[Void]\n  return error(\"full\") if text.size > 0\n\n  ok()\nend\n\n"
            "def store[T](value: T) -> Int\n  comptime for field in T.members\n    %s\n  end\n\n  1\nend\n\n"
            "def main() -> Void\n  puts(store(User(name: \"a\", age: 1)))\nend\n" % line)


MAKE = "def make[T]() -> Result[T]\n  T.build do |field|\n    13\n  end\nend\n\n"


def heavy(fields, lines):
    """Two nested comptime loops over a struct of `fields` Int fields, with a body of `lines` lines."""
    body = "".join("      total += w[a] * %d + w[b]\n" % index for index in range(lines))
    return wide(fields, 2).replace("      total += w[a] + w[b]\n", body)


def loops(name, last):
    """A template `name` with a 10x10 comptime loop over Wide whose result adds `last`."""
    return ("def %s\n  w = Wide(%s)\n  total = 0\n  comptime for a in Wide.members\n"
            "    comptime for b in Wide.members\n      total += w[a] + w[b]\n    end\n  end\n\n  %s\nend\n\n"
            % (name, ", ".join("f%d: 1" % index for index in range(10)), last))


WIDE = "struct Wide\n" + "".join("  f%d: Int\n" % index for index in range(10)) + "end\n\n"
TREE = WIDE + "".join(loops("t%d[T](v: T) -> Int" % depth, "total + t%d(some(v)) + t%d([v])" % (depth + 1, depth + 1))
                      for depth in range(8)) + loops("t8[T](v: T) -> Int", "total") \
    + "def main() -> Void\n  puts(t0(1))\nend\n"
SPREAD = WIDE + loops("heavy[T](v: T, depth: Int) -> Int",
                      "return total if depth <= 0\n\n  total + heavy(some(v), depth - 1) + heavy([v], depth - 1)") \
    + "def main() -> Void\n  puts(heavy(0, 8))\nend\n"


# (name, program, code or None, the text the span covers or None)
CASES = [
    ("a stranger forges a private struct through JSON.decode", stranger('C.forge("{}")', True),
     "CHECK-PRIVATE-FIELD", 'C.forge("{}")'),
    ("a stranger reads a private struct through Term.encode", stranger("C.pack(C.open())"), "CHECK-PRIVATE-FIELD",
     "C.open()"),
    ("a stranger forges a private struct through Term.decode", stranger('C.unpack("x")', True),
     "CHECK-PRIVATE-FIELD", 'C.unpack("x")'),
    ("a stranger reads a private struct through JSON.schema", stranger("C.shape(C.open())"), "CHECK-PRIVATE-FIELD",
     "C.open()"),
    ("the owner's struct through Term.encode", owner("L.pack(open())"), None, None),
    ("the owner's struct through JSON.schema", owner("L.shape(open())"), None, None),
    ("the owner's struct through JSON.decode", owner('found: Result[Conn] = L.forge("{}")\n  found.ok?.to_s'), None,
     None),
    ("a local read only in a branch the type does not take",
     {"main.agc": 'import L from "lib"\n\nstruct Blob\n  name: String\n  tag: String\nend\n\n'
                  'def main() -> Void\n  puts(L.ints(Blob(name: "a", tag: "t")))\nend\n', "lib.agc": UNUSED},
     None, None),
    ("a dropped value that is a Result for one type",
     HOLD + "def main() -> Void\n  r: Result[Int] = ok(1)\n  puts(hold(1))\n  puts(hold(r))\nend\n", None, None),
    ("with on the caller's public struct",
     {"main.agc": 'import L from "lib"\n\nstruct Login\n  user: String\n  password: String\nend\n\n'
                  'def main() -> Void\n  puts(L.redact(Login(user: "ana", password: "x")))\nend\n', "lib.agc": REDACT},
     None, None),
    ("two nested loops within the budget", wide(30, 2), None, None),
    ("three nested loops past the budget", wide(30, 3), "CHECK-EXPANSION-LIMIT", "Wide.members"),
    ("four nested loops past the budget", wide(20, 4), "CHECK-EXPANSION-LIMIT", "Wide.members"),
    ("two nested loops over a long body past the budget", heavy(30, 50), "CHECK-EXPANSION-LIMIT", "Wide.members"),
    ("a tree of templates whose instances reach past the budget", TREE, "CHECK-EXPANSION-LIMIT", "Wide.members"),
    ("a template that spreads into instances past the budget", SPREAD, "CHECK-EXPANSION-LIMIT", "Wide.members"),
    ("a dropped Result in a comptime body of an instance", store('save("#{field.name}=#{value[field]}")'),
     "CHECK-UNUSED-RESULT", 'save("#{field.name}=#{value[field]}")'),
    ("a dropped value in a comptime body of an instance", store('"#{field.name}".upcase'), "CHECK-UNUSED-VALUE",
     '"#{field.name}".upcase'),
    ("a dropped lambda in a comptime body of an instance", store("->(x: Int) { x }"), "CHECK-UNUSED-VALUE",
     "->(x: Int) { x }"),
    ("an unused variable in a comptime body of an instance", store("unused = 5"), "CHECK-UNUSED-VARIABLE",
     "unused = 5\n"),
    ("T.build of a sealed builtin record in an instance",
     MAKE + "def main() -> Void\n  d: Result[Time.Date] = make()\n  puts(d.ok?)\nend\n", "CHECK-NOT-CONSTRUCTIBLE",
     "T.build"),
]

batch = Batch()
checked = batch.fixture()


@batch.table("name, source, code, text", CASES, program=lambda name, source, *_: source)
def test_model_rule(checked, name, source, code, text):
    found = checked(source)
    assert_rule(found, source if isinstance(source, str) else source["main.agc"], code, text)
