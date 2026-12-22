"""Checker rules through the product CLI: where diagnostics point, pipes, the nesting limit and the `_` discard.

These are the cases of the old checker test about the spans of diagnostics, the pipe rules and the nesting
limit. The other cases are in tests/test_spec_checker_rest.py.

Each program is written to a file and checked with `--json check FILE`. A test asserts the diagnostic code and its
range (the 1-based line and column of the start and of the end, which is exclusive). Message and help texts are not
asserted (AGENTS.md). The programs are also in the frozen corpus (tests/fixtures/frontend/frozen/corpus/), which the
Agentica checker is compared with, except the `_` discard programs and the CHECK-UNUSED-VARIABLE ones at the end.
"""
from tests.agentica_test import cli, run
from tests.spec_support import check_many, covered


def main_with(body):
    return "def main() -> Void\n%s\nend\n\n" % body


def links(count):
    return " + x" * count


def nested_chains(levels, length):
    """`levels` chains of `length` links, each inside the right operand of the first link of the next."""
    text = "x"
    for _ in range(levels):
        text = "x + (" + text + ")" + links(length)
    return text


def position(point):
    return point["line"], point["column"]


PIPE_HELPERS = ("def add(a: Int, b: Int) -> Int\n  return a + b\nend\n\n"
                "def parse(text: String) -> Result[Int]\n  return text.to_i\nend\n\n"
                "def load(path: String) -> Result[Int]\n"
                "  text = path |> try File.read_text(1000)\n"
                "  return text |> parse()\n"
                "end\n\n")

METHOD_PIPE_HELPERS = ("def f(n: Int) -> Int\n  return n\nend\n\n"
                       "def g(n: Int) -> Result[Int]\n  return ok(n)\nend\n\n")


def verify(cases, tmp_path):
    """Check the programs of CASES with one `--json check` and assert each case: (text, None) is a clean program, and
    (text, code, start, covers) a diagnostic with that code, start position and covered text (start and covers may be
    None). Returns the diagnostics in the order of the cases."""
    check = check_many([case[0] for case in cases], tmp_path)
    found = []
    wrong = []
    for text, code, *rest in cases:
        start, covers = (rest + [None, None])[:2]
        diagnostic = check(text)
        found.append(diagnostic)
        got = None if diagnostic is None else diagnostic["code"]
        if got != code:
            wrong.append((text, code, got))
        elif code is not None:
            if start is not None and position(diagnostic["range"]["start"]) != start:
                wrong.append((text, start, position(diagnostic["range"]["start"])))
            if covers is not None and covered(text, diagnostic["range"]) != covers:
                wrong.append((text, covers, covered(text, diagnostic["range"])))
    assert wrong == [], wrong
    return found


def test_diagnostics_point_at_the_offending_source(tmp_path):
    cases = [
        (main_with('  x: Int = "s"'), "CHECK-TYPE-MISMATCH", (2, 12), '"s"'),
        (main_with("  x = missing"), "CHECK-UNKNOWN-NAME", (2, 7), "missing"),
        (main_with('  x = 1 + "a"'), "CHECK-TYPE-MISMATCH", (2, 9), "+"),
    ]
    verify(cases, tmp_path)


def test_a_field_named_with_cannot_hold_a_function(tmp_path):
    verify([("struct Hooks\n  with: Fn[Int, Int]\nend\n\ndef main() -> Void\nend\n\n",
             "CHECK-REDEFINED-NAME", (2, 3), "with: Fn[Int, Int]\n"),
            ("struct Hooks\n  with: Int\n  run: Fn[Int, Int]\nend\n\ndef main() -> Void\nend\n\n", None)], tmp_path)


def test_gc_is_a_reserved_module_with_effects(tmp_path):
    verify([("struct GC\nend\n\n" + main_with(""), "CHECK-REDEFINED-NAME", (1, 1), "struct GC\nend\n"),
            ("module GC\n  def f() -> Int = 1\nend\n\n" + main_with(""), "CHECK-REDEFINED-NAME", (1, 8), "GC"),
            ("STATS = GC.stat\n\n" + main_with(""), "CHECK-CONSTANT-EXPRESSION", (1, 9), "GC.stat"),
            (main_with("  GC.enable()\n"), "CHECK-UNKNOWN-NAME", (2, 3), "GC.enable()"),
            (main_with("  GC.disable()\n"), "CHECK-UNKNOWN-NAME", (2, 3), "GC.disable()"),
            (main_with("  s: GC.Stat = GC.stat\n  GC.start\n  GC.collect\n  puts(s.count + s.heap_bytes + s.free_bytes)\n"), None)],
           tmp_path)


def test_error_is_a_reserved_type_name(tmp_path):
    # The builtin Error record (#671) owns the name, so the VM never takes a program's own struct for it.
    main = "def main() -> Void\nend\n"
    verify([("struct Error\n  message: String\nend\n\n" + main, "CHECK-REDEFINED-NAME", (1, 1),
             "struct Error\n  message: String\nend\n"),
            ("enum Error\n  Bad\nend\n\n" + main, "CHECK-REDEFINED-NAME", (1, 1), "enum Error\n  Bad\nend\n")],
           tmp_path)


FN_FIELD = ("struct Hooks\n  run: Fn[Int, Int]\n  note: Fn[String, Void]\n  to_s: Fn[Int]\n  size: Int\nend\n\n"
            "struct Store[T]\n  get: Fn[String, T]\nend\n\n"
            "def one(n: Int) -> Int\n  return n\nend\n\n"
            "def zero() -> Int\n  return 0\nend\n\n"
            "def say(text: String) -> Void\n  puts(text)\nend\n\n"
            "def name_of(key: String) -> String\n  return key\nend\n\n")


def fn_field_main(body):
    return FN_FIELD + main_with("  h = Hooks(run: &one, note: &say, to_s: &zero, size: 1)\n" + body)


def test_an_fn_field_is_called_like_a_method(tmp_path):
    verify([
        (fn_field_main("  puts(h.run(h.run(1)))\n  h.note(\"x\")\n  puts(h.to_s())\n  puts(h.run.call(2))"), None),
        (FN_FIELD + main_with("  s = Store(get: &name_of)\n  puts(s.get(\"a\").upcase)"), None),
        (fn_field_main("  puts(h.run(1, 2))"), "CHECK-ARITY", (30, 8), "h.run(1, 2)"),
        (fn_field_main('  puts(h.run("a"))'), "CHECK-TYPE-MISMATCH", (30, 14), '"a"'),
        (fn_field_main('  text: String = h.run(1)'), "CHECK-TYPE-MISMATCH", (30, 18), "h.run(1)"),
    ], tmp_path)


def test_only_an_fn_field_can_be_called_like_a_method(tmp_path):
    verify([(fn_field_main("  puts(h.size(1))"), "CHECK-UNKNOWN-METHOD", (30, 8), "h.size(1)"),
            (fn_field_main("  puts(h.missing(1))"), "CHECK-UNKNOWN-METHOD", (30, 8), "h.missing(1)")], tmp_path)


def test_pipe_calls_user_functions_and_builtins(tmp_path):
    bodies = (
        "  n: Int = 1 |> add(2) |> add(3)\n  puts(n)",
        '  r: Result[Int] = " 4 ".strip |> parse()\n  puts(r.unwrap!)',
    )
    verify([(PIPE_HELPERS + main_with(body), None) for body in bodies]
           + [(PIPE_HELPERS + main_with('  n = "a" |> add(1)'), "CHECK-TYPE-MISMATCH", (15, 7), '"a"')]
           + [(PIPE_HELPERS + main_with(body), code) for body, code in (
               ("  n = 1 |> add()\n  puts(n)", "CHECK-ARITY"), ("  n = 1 |> missing()", "CHECK-UNKNOWN-NAME"))],
           tmp_path)


def test_pipe_into_a_builtin_with_a_method_form_is_pipe_method(tmp_path):
    strip = main_with('  s = " a "\n  t = s |> String.strip()\n  puts(t)')
    tried = (METHOD_PIPE_HELPERS + "def h() -> Result[String]\n  z = 1 |> try g() |> Int.to_s()\n"
             "  return ok(z)\nend\n\n")
    cases = [
        main_with('  s = "a,b"\n  xs = s.strip |> String.split(",")\n  puts(xs.size)'),
        main_with('  n = "a" + "b" |> String.length()'),
        METHOD_PIPE_HELPERS + main_with("  z = 1 |> f() |> Int.to_s()"),
        tried + main_with("  puts(1)"),
        METHOD_PIPE_HELPERS + main_with("  xs = [1, 2]\n  ys = xs |> List.map() do |v: Int| v |> f() end"),
        main_with("  xs = [1, 2]\n  ys = (xs |> List.map()) do |v: Int| v end"),
    ]
    verify([(strip, "CHECK-PIPE-METHOD", (3, 12), "String.strip()")]
           + [(text, "CHECK-PIPE-METHOD") for text in cases], tmp_path)


def test_an_old_name_of_a_builtin_is_an_unknown_method_or_name(tmp_path):
    # The Ruby name is the only name (#574): the old one is an error with a help (it names the Ruby form).
    cases = [
        ('  puts(" a ".trim)', "CHECK-UNKNOWN-METHOD", (2, 8), '" a ".trim'),
        ('  puts("12".to_int!)', "CHECK-UNKNOWN-METHOD", (2, 8), '"12".to_int!'),
        ('  puts("ab".starts_with?("a"))', "CHECK-UNKNOWN-METHOD", (2, 8), '"ab".starts_with?("a")'),
        ("  puts(2.5.to_int!)", "CHECK-UNKNOWN-METHOD", (2, 8), "2.5.to_int!"),
        ('  puts(String.trim(" a "))', "CHECK-UNKNOWN-NAME", (2, 8), 'String.trim(" a ")'),
        ("  puts(String.from_int(1))", "CHECK-UNKNOWN-NAME", (2, 8), "String.from_int(1)"),
        ("  puts(Float.from_int(1))", "CHECK-UNKNOWN-NAME", (2, 8), "Float.from_int(1)"),
        ("  f = &String.to_int", "CHECK-UNKNOWN-NAME", (2, 7), "&String.to_int"),
    ]
    found = verify([(main_with(body), *rest) for body, *rest in cases], tmp_path)
    for (body, *_), diagnostic in zip(cases, found):
        assert diagnostic.get("help"), body


def test_length_and_size_are_both_methods_of_string_list_map_set_and_range(tmp_path):
    body = ('  m: Map[String, Int] = {}\n  xs: List[Int] = [1]\n  s = Set.new([1])\n'
            '  puts("ab".length + "ab".size + xs.length + xs.size + m.length + m.size + s.length + s.size)\n'
            '  puts((1..3).length + (1..3).size)')
    verify([(main_with(body), None), (main_with("  puts(1.length)"), "CHECK-UNKNOWN-METHOD")], tmp_path)


def test_expressions_and_statements_nest_at_most_1000_levels(tmp_path):
    deep = main_with("  x = 1\n  y = " + nested_chains(3, 500) + "\n  puts(y)")
    nested_ifs = ("".join("  if x == 1\n" for _ in range(300)) + "  y = " + nested_chains(2, 500) + "\n"
                  + "".join("  end\n" for _ in range(300)))
    found = verify([(main_with("  x = 1\n  y = x" + links(count) + "\n  puts(y)"), None) for count in (997, 998)]
                   + [(deep, "CHECK-TOO-DEEP", (3, 12)),
                      (main_with("  x = 1\n" + nested_ifs), "CHECK-TOO-DEEP", (303, 12))], tmp_path)
    assert covered(deep, found[2]["range"]).startswith("x "), deep


DISCARD_HELPERS = "def f(x: Int) -> Int\n  return x\nend\n\n"


def discard_program(body, helpers=DISCARD_HELPERS):
    return helpers + main_with(body)


def test_reading_a_discard_is_an_unknown_name(tmp_path):
    cases = [
        ("  _ = f(1)\n  puts(_)", "CHECK-UNKNOWN-NAME", (7, 8), "_"),
        ("  for _ in [1]\n    puts(_)\n  end", "CHECK-UNKNOWN-NAME", (7, 10), "_"),
        ("  _ = 1\n  _ += 1", "CHECK-UNKNOWN-NAME", (7, 3), "_"),
        ('  _ = puts("x")', "CHECK-VOID-VALUE", (6, 7), 'puts("x")'),
    ]
    verify([(discard_program(body), *rest) for body, *rest in cases], tmp_path)


def test_a_discard_checks_and_runs_wherever_a_name_is_bound(tmp_path):
    g = "def g(_: Int, _: Int) -> Int\n  return 7\nend\n\n"
    programs = [
        (discard_program("  total = 0\n  for _ in 0...3\n    _ = f(1)\n    total += 1\n  end\n  puts(total)"),
         ["3"]),
        (discard_program("  total = 0\n  for _ in [5, 6]\n    _ = f(1)\n    total += 1\n  end\n  puts(total)"),
         ["2"]),
        (discard_program("  [1, 2].each do |_|\n    _ = f(1)\n    _ = \"text\"\n  end\n"
                         "  {\"a\": 1}.each do |_, _|\n    puts(\"pair\")\n  end\n"
                         "  for _ in [1]\n    for _ in [2]\n      puts(\"inner\")\n    end\n  end"),
         ["pair", "inner"]),
        (discard_program("  _ = f(1)\n  [1].each do |x|\n    _ = f(x)\n  end\n  puts(\"done\")"), ["done"]),
        (discard_program("  puts(g(1, 2))", g), ["7"]),
    ]
    verify([(text, None) for text, _ in programs], tmp_path / "checked")
    for text, lines in programs:
        path = tmp_path / "run.agc"
        path.write_text(text, encoding="utf-8")
        result = run(cli() + [str(path)])
        assert (result.code, result.stdout.splitlines()) == (0, lines), (text, result.stderr)


def test_type_members_reads_a_struct_imported_by_name_or_through_an_alias(agentica_check):
    models = "struct User\n  id: Int\nend\n\nenum Role\n  Admin\nend\n\n"
    root = (
        'import {User, Role} from "models"\n'
        'import Models from "models"\n\n'
        "def main() -> Void\n"
        "  by_name: List[StructMember] = User.members\n"
        "  through_alias: List[StructMember] = Models.User.members\n"
        "  puts(by_name.size + through_alias.size)\n"
        "%s"
        "end\n\n"
    )
    assert agentica_check({"main.agc": root % "", "models.agc": models}) is None

    called = "import Models from \"models\"\n\ndef main() -> Void\n  puts(Models.User.members().size)\nend\n\n"
    found = agentica_check({"main.agc": called, "models.agc": models})
    assert found["code"] == "CHECK-TYPE-MISMATCH"
    assert covered(called, found["range"]) == "Models.User"

    found = agentica_check({"main.agc": root % "  puts(Role.members.size)\n", "models.agc": models})
    assert found["code"] == "CHECK-UNKNOWN-METHOD"
    assert covered(root % "  puts(Role.members.size)\n", found["range"]) == "Role.members"


def test_type_members_of_a_struct_past_the_chunk_size_keeps_every_field_in_order(tmp_path):
    # One `list` instruction gathers 255 items, so 256 fields need a second chunk joined with List.concat.
    fields = "".join("  f%d: Int\n" % number for number in range(256))
    text = (
        "struct Wide\n%send\n\n"
        "def main() -> Void\n"
        "  names = Wide.members.map do |m: StructMember| m.name end\n"
        "  puts(names.size)\n"
        "  puts(names[0])\n"
        "  puts(names[255])\n"
        "  puts(Wide.members.size)\n"
        "end\n\n"
    ) % fields
    path = tmp_path / "wide.agc"
    path.write_text(text, encoding="utf-8")
    result = run(cli() + [str(path)])
    assert (result.code, result.stdout.splitlines()) == (0, ["256", "f0", "f255", "256"]), result.stderr


UPDATE_HELPERS = ("def step(n: Int) -> Result[Int] = ok(n + 1)\n\n"
                  "def double(n: Int) -> Int = n * 2\n\n"
                  "def price(n: Int) -> Int = n * 2\n\n"
                  "def wrap(n: Int) -> Int = n\n\n")


def update_program(head, body, imports=""):
    """`run` sets up a name with `head` and updates it in a loop with `body`; `main` calls it."""
    each = "v" if "(v)" in body else "_"
    return (imports + UPDATE_HELPERS + "def run() -> Result[Void]\n%s  for %s in [1, 2, 3]\n%s  end\n  ok()\nend\n\n"
            % (head, each, body) + "def main() -> Void\n  puts(run().ok?)\nend\n\n")


COUNT = "  count = 0\n"
TOTAL = "  total = 0\n"
PATH = '  path = "/etc/hostname"\n'
LIST = "  xs: List[Int] = []\n"


def test_a_name_that_flows_into_a_call_for_its_new_value_is_read(tmp_path):
    # The value of the name goes into a call that can fail or has effects, so the call needs it (#1793): the operand
    # of a try, the receiver of unwrap!, the arguments of a call of the program or of an invoke.
    verify([(update_program(head, body), None) for head, body in [
        (COUNT, "    count = try step(count)\n"),
        (COUNT, "    count = step(count).unwrap!\n"),
        (COUNT, "    count = double(count)\n"),
        (COUNT, "    count = double(count + 1)\n"),
        (COUNT, "    count = double([1].map { |n| n + count }.size)\n"),
        (COUNT, "    count = count |> try step()\n"),
        (TOTAL, "    total = total + double(total)\n"),
        (PATH, "    path = try File.read_text(path, 1000)\n"),
        (PATH, "    path = File.read_text(path, 1000).unwrap!\n"),
        (COUNT + "  f = &double\n", "    count = f.call(count)\n"),
    ]], tmp_path)


def test_a_name_that_only_feeds_a_new_value_is_still_unused(tmp_path):
    # A call beside the read of the name, a builtin by name, or a call of the standard library does not need it.
    queue = 'import Queue from "std/queue"\n\n'
    cases = [
        (TOTAL, "    total += price(v)\n", ""),
        (TOTAL, "    total = total + price(v)\n", ""),
        (LIST, "    xs = xs.push(wrap(v))\n", ""),
        (TOTAL, "    total = total + try step(v)\n", ""),
        (TOTAL, "    total = total + 1 + try step(2)\n", ""),
        (TOTAL, "    total = total + 1\n", ""),
        (PATH, '    path = String.replace(path, "a", "b")\n', ""),
        ("  q: Queue.Queue[String] = Queue.new()\n", '    q = Queue.push(q, "a")\n', queue),
    ]
    texts = [update_program(head, body, imports) for head, body, imports in cases]
    found = verify([(text, "CHECK-UNUSED-VARIABLE") for text in texts], tmp_path)
    for (head, body, _), text, diagnostic in zip(cases, texts, found):
        first = text.splitlines().index(head.splitlines()[-1]) + 1
        assert position(diagnostic["range"]["start"]) == (first, 3), body


DURATION = "NONE = 0\n\nLATER = -NONE\n\n"
TASK = ("  t = Task.spawn do 1 end\n  ch: Channel[Int] = Channel.new(1)\n  ms = 0\n"
        "  _ = [t, t]\n  _ = ch.empty? or ms > 0\n")


def test_a_literal_duration_below_what_the_builtin_takes_is_invalid(tmp_path):
    # A timed await and a Task.map timeout take 1 ms or more, there being no poll with 0 (#2075); a sleep and the
    # channel timeouts take 0 or more. A literal, a negated one or a constant of one is checked; anything else keeps
    # the runtime check (RUNTIME-INVALID-DURATION).
    def program(line):
        return DURATION + main_with(TASK + "  " + line)

    bad = "CHECK-INVALID-DURATION"
    verify([
        (program("puts(Task.await(t, 0))"), bad, (11, 22), "0"),
        (program("puts(Task.await(t, -1))"), bad, (11, 22), "-1"),
        (program("puts(Task.await(t, NONE))"), bad, (11, 22), "NONE"),
        (program("puts(Task.await(t, LATER))"), bad, (11, 22), "LATER"),
        (program("puts(Task.await(t, timeout_ms: 0))"), bad, (11, 34), "0"),
        (program("puts(Task.map([1], 2, 0) do |n| ok(n) end)"), bad, (11, 25), "0"),
        (program("Task.sleep(-1)"), bad, (11, 14), "-1"),
        (program("puts(ch.recv(-1))"), bad, (11, 16), "-1"),
        (program("puts(ch.send(1, -9223372036854775808))"), bad, (11, 19), "-9223372036854775808"),
        (program("puts(ch.address.send(1, -5))"), bad, (11, 27), "-5"),
        (program("puts(t |> Task.await(0))"), bad, (11, 24), "0"),
        (program("puts(ch.lazy(-1).first(1))"), bad, (11, 16), "-1"),
        (program("puts(Task.map([1], 2, timeout_ms: 0) do |n| ok(n) end)"), bad, (11, 37), "0"),
        (program("puts(Task.await(t, ms))\n  puts(Task.await(t, 1))\n  Task.sleep(ms - 1)"), None),
        (program("puts(ch.recv(0))\n  Task.sleep(0)\n  puts(ch.send(1, NONE))"), None),
    ], tmp_path)


ACTOR = ('import Actor from "std/actor"\n\nNONE = 0\n\nLATER = -1\n\nenum Msg\n  Ask(Actor.Reply[Int])\n  Ping\nend\n\n'
         "def use(address: Address[Msg], actor: Actor.Ref[Int, Msg], ms: Int) -> Void\n  _ = [address, address]\n"
         "  _ = [actor, actor]\n  _ = ms\n%s\nend\n\n" + main_with("  puts(1)"))


def test_a_literal_duration_below_what_an_actor_call_takes_is_invalid(tmp_path):
    # Actor.cast, send and call pass their timeout to Address.send (0 or more), and Actor.stop to Task.await (1 ms or
    # more), so a literal below that fails check as for the builtins (#2085); a variable keeps the runtime check.
    def program(line):
        return ACTOR % ("  " + line)

    bad = "CHECK-INVALID-DURATION"
    verify([
        (program("puts(Actor.call(address, -1) do |reply| Msg.Ask(reply) end)"), bad, (16, 28), "-1"),
        (program("puts(Actor.call(address, LATER) do |reply| Msg.Ask(reply) end)"), bad, (16, 28), "LATER"),
        (program("puts(Actor.cast(address, Msg.Ping, -1))"), bad, (16, 38), "-1"),
        (program("puts(Actor.cast(address, Msg.Ping, timeout_ms: LATER))"), bad, (16, 50), "LATER"),
        (program("puts(Actor.send(address, ->(reply: Actor.Reply[Int]) { Msg.Ask(reply) }, -1).ok?)"), bad, (16, 76),
         "-1"),
        (program("puts(Actor.stop(actor, 0))"), bad, (16, 26), "0"),
        (program("puts(Actor.stop(actor, NONE))"), bad, (16, 26), "NONE"),
        # The rule follows the module, whatever name the file gives it.
        (program("puts(Actor.stop(actor, 0))").replace('import Actor from', 'import A from').replace("Actor.", "A."),
         bad, (16, 22), "0"),
        (program("puts(Actor.stop(actor, ms))\n  puts(Actor.stop(actor, 1))\n  puts(Actor.cast(address, "
                 "Msg.Ping, 0))\n  puts(Actor.call(address, ms - 1) do |reply| Msg.Ask(reply) end)"), None),
    ], tmp_path)
