"""`case` guards (`pattern if condition ->`), nested patterns and `case` as a value, through the product CLI.

Each case writes a program (one file, or several for the import-alias rules) and runs `--json check FILE`, or runs it.
A rejected program is asserted by its diagnostic code and the source text its range covers; a good one checks clean or
prints what the rule says. Message and help texts are not asserted (AGENTS.md).
"""
import itertools
import json
import re
import time
from collections import namedtuple

import pytest

from tests.agentica_test import cli, run
from tests.spec_support import assert_multi_file_case, assert_single_file_case, check_many, covered

# A range that starts with this text (a whole `case` or an arm: the range runs to its end).
Starts = namedtuple("Starts", "text")

ENUMS = ('enum Option\n  Some(Int)\n  None\nend\n\n'
         'enum Shape\n  Dot\n  Circle(Int)\n  Pair(Int, Int)\n  Boxed(Option)\nend\n\n')


def main_with(body, helpers=ENUMS):
    return helpers + "def main() -> Void\n" + body + "end\n\n"


def case_of(arms, scrutinee="Shape.Dot"):
    """A program whose main() is `case SCRUTINEE` over the arm lines (each indented by four spaces)."""
    lines = "".join("    " + arm + "\n" for arm in arms)
    return main_with("  shape = " + scrutinee + "\n  case shape\n" + lines + "  end\n")


def case_value_of(arms):
    """A program whose main() assigns `case shape` over the arm lines (each indented by four spaces)."""
    lines = "".join("    " + arm + "\n" for arm in arms)
    return main_with("  shape = Shape.Dot\n  x = case shape\n" + lines + "  end\n  puts(x)\n")


def tail_if(call, yes, no=None, helpers="", after=""):
    """A program whose main() calls `CALL do |n|` with a block that is one `if n > 1`; no `else` when NO is None."""
    other = "    else\n      " + no + "\n" if no is not None else ""
    return main_with("  " + call + " do |n|\n    if n > 1\n      " + yes + "\n" + other + "    end\n  end\n" + after,
                     helpers)


def tail_if_task(kind, yes, no):
    """A program that gives a Task whose block is one `if` where a KIND is wanted."""
    return main_with("  start(1)\n", "def compute() -> Int = 5\n\ndef start(n: Int) -> " + kind + "\n"
                     "  t = Task.spawn do\n    if n > 1\n      " + yes + "\n    else\n      " + no + "\n    end\n"
                     "  end\n  t\nend\n\n")


GIVERS = ("struct Twin[T]\n  a: T\n  b: T\nend\n\ndef small() -> Int8 = 3\n\ndef show[T](x: T) -> T = x\n\n"
          "def with_lock[T](f: Fn[T]) -> T = f.call()\n\n"
          "def fold[T, U](xs: List[T], first: U, f: Fn[U, U]) -> U = f.call(first)\n\n"
          "def apply[T](f: Fn[Result[T]]) -> Result[T] = f.call()\n\n")


def tail_branches(*branches, kind="Task[Void]", call="Task.spawn do"):
    """A program that gives a KIND whose block is one `if` with these branches, each a list of lines."""
    heads = ["if n == 0"] + ["elsif n == %d" % at for at in range(1, len(branches) - 1)] + ["else"]
    lines = [line for head, body in zip(heads, branches) for line in [head, *("  " + text for text in body)]]
    return GIVERS + main_with("  start(1)\n", "def start(n: Int) -> " + kind + "\n  xs = [n]\n  _ = xs\n  " + call + "\n"
                             + "".join(f"    {line}\n" for line in [*lines, "end"]) + "  end\nend\n\n")


# (title, program, code, text the range covers): code None means the program checks clean.
SINGLE_FILE = [
    # Guards.
    ("a guard reads the names of its pattern",
     case_of(["Shape.Circle(r) if r > 3 -> puts(r)", "Shape.Circle(_) -> puts(0)",
              "Shape.Pair(a, b) if a < b -> puts(b)", "Shape.Pair(_, _) -> puts(0)", "Shape.Boxed(_) -> puts(1)",
              "Shape.Dot -> puts(2)"]), None, None),
    ("a guard must be a Bool",
     case_of(["Shape.Circle(r) if r -> puts(r)", "_ -> puts(0)"]), "CHECK-TYPE-MISMATCH", "r"),
    ("a guard of a wildcard arm must be a Bool",
     case_of(["_ if 1 -> puts(0)", "_ -> puts(1)"]), "CHECK-TYPE-MISMATCH", "1"),
    ("a guard does not see the names of another arm",
     case_of(["Shape.Circle(r) -> puts(r)", "Shape.Pair(a, _) if r > 1 -> puts(a)", "_ -> puts(0)"]),
     "CHECK-UNKNOWN-NAME", "r"),
    ("a guarded arm does not cover its variant",
     case_of(["Shape.Dot if 1 > 2 -> puts(0)", "Shape.Circle(_) -> puts(1)", "Shape.Pair(_, _) -> puts(2)",
              "Shape.Boxed(_) -> puts(3)"]), "CHECK-NON-EXHAUSTIVE-CASE", Starts("case shape")),
    ("a guarded arm and an unguarded arm of the same variant cover it",
     case_of(["Shape.Dot if 1 > 2 -> puts(0)", "Shape.Dot -> puts(5)", "Shape.Circle(_) -> puts(1)",
              "Shape.Pair(_, _) -> puts(2)", "Shape.Boxed(_) -> puts(3)"]), None, None),
    ("the same pattern may come again after a guarded arm, guarded or not",
     case_of(["Shape.Circle(r) if r > 9 -> puts(r)", "Shape.Circle(r) if r > 5 -> puts(r)",
              "Shape.Circle(r) -> puts(r)", "_ -> puts(0)"]), None, None),
    ("an unguarded arm covers its variant for the arms after it",
     case_of(["Shape.Circle(r) -> puts(r)", "Shape.Circle(r) if r > 5 -> puts(r)", "_ -> puts(0)"]),
     "CHECK-UNREACHABLE-CASE-ARM", Starts("Shape.Circle(r) if r > 5 -> puts(r)")),
    ("a guarded catch-all does not make the case exhaustive",
     case_of(["Shape.Dot -> puts(0)", "_ if 1 > 2 -> puts(1)"]), "CHECK-NON-EXHAUSTIVE-CASE", Starts("case shape")),
    ("a guarded catch-all may come before arms",
     case_of(["_ if 1 > 2 -> puts(1)", "Shape.Dot -> puts(0)", "_ -> puts(2)"]), None, None),
    ("an unguarded catch-all makes the arms after it unreachable, guarded or not",
     case_of(["_ -> puts(1)", "Shape.Dot if 1 > 2 -> puts(0)"]), "CHECK-UNREACHABLE-CASE-ARM",
     Starts("Shape.Dot if 1 > 2 -> puts(0)")),
    ("literals with guards need a final catch-all",
     main_with("  n = 3\n  case n\n    1 if n > 0 -> puts(1)\n    2 -> puts(2)\n  end\n"),
     "CHECK-NON-EXHAUSTIVE-CASE", Starts("case n")),
    ("a literal may come again after a guarded literal arm",
     main_with("  n = 3\n  case n\n    1 if n > 5 -> puts(0)\n    1 -> puts(1)\n    _ -> puts(2)\n  end\n"),
     None, None),
    ("a guard calls functions and builtins",
     'def small?(n: Int) -> Bool\n  return n < 10\nend\n\n'
     + main_with("  n = 3\n  case n\n    _ if small?(n) and n.to_s.length == 1 -> puts(1)\n    _ -> puts(2)\n  end\n",
                 ""), None, None),
    # Nested patterns.
    ("a literal, a name and _ in payload positions",
     case_of(["Shape.Pair(1, y) -> puts(y)", "Shape.Pair(-2, _) -> puts(0)", "Shape.Pair(x, 3) -> puts(x)",
              "Shape.Pair(_, _) -> puts(9)", "Shape.Circle(_) -> puts(1)", "Shape.Boxed(_) -> puts(1)",
              "Shape.Dot -> puts(2)"]), None, None),
    ("a nested variant and ok(...) and error(...)",
     case_of(["Shape.Boxed(Option.Some(n)) -> puts(n)", "Shape.Boxed(Option.None) -> puts(0)",
              "Shape.Boxed(_) -> puts(1)", "_ -> puts(2)"]), None, None),
    ("nested patterns to a depth of three",
     'enum Deep\n  Leaf(Int)\n  Node(Deep)\nend\n\n'
     + main_with("  d = Deep.Node(Deep.Node(Deep.Leaf(4)))\n  case d\n"
                 "    Deep.Node(Deep.Node(Deep.Leaf(n))) -> puts(n)\n    _ -> puts(0)\n  end\n", ""), None, None),
    ("a pattern in a Result payload",
     main_with("  r: Result[Option] = Result.Ok(Option.Some(1))\n  case r\n    ok(Option.Some(n)) -> puts(n)\n"
               "    ok(_) -> puts(0)\n    error(e) if e.message == \"x\" -> puts(1)\n    error(_) -> puts(2)\n  end\n"), None,
     None),
    # The payload of error(...) is an Error, so a text literal in its slot has the wrong type.
    ("a text literal in an error payload",
     main_with("  r: Result[Int] = Result.Ok(1)\n  case r\n    ok(_) -> puts(0)\n    error(\"x\") -> puts(1)\n"
               "    error(_) -> puts(2)\n  end\n"), "CHECK-PATTERN-TYPE", '"x"'),
    ("a literal of the wrong type in a payload position",
     case_of(["Shape.Circle(\"a\") -> puts(0)", "_ -> puts(1)"]), "CHECK-PATTERN-TYPE", '"a"'),
    ("a literal in the position of a non-primitive payload",
     case_of(["Shape.Boxed(1) -> puts(0)", "_ -> puts(1)"]), "CHECK-PATTERN-TYPE", "1"),
    ("a nested variant of another enum",
     case_of(["Shape.Boxed(Shape.Dot) -> puts(0)", "_ -> puts(1)"]), "CHECK-PATTERN-TYPE", "Shape.Dot"),
    ("a nested variant that the enum does not have",
     case_of(["Shape.Boxed(Option.Maybe(1)) -> puts(0)", "_ -> puts(1)"]), "CHECK-UNKNOWN-VARIANT",
     "Option.Maybe(1)"),
    ("a nested variant with the wrong number of positions",
     case_of(["Shape.Boxed(Option.Some(1, 2)) -> puts(0)", "_ -> puts(1)"]), "CHECK-ARITY", "Option.Some(1, 2)"),
    ("a name may appear once in an arm, also across nesting",
     case_of(["Shape.Pair(a, a) -> puts(a)", "_ -> puts(1)"]), "CHECK-SHADOWED-NAME", "Shape.Pair(a, a)"),
    ("a name in a nested pattern may not repeat a name that is visible",
     main_with("  n = 5\n  r: Result[Option] = Result.Ok(Option.Some(1))\n  case r\n"
               "    ok(Option.Some(n)) -> puts(n)\n    _ -> puts(0)\n  end\n"),
     "CHECK-SHADOWED-NAME", "Option.Some(n)"),
    ("a name may not repeat in two nested patterns of one arm",
     'enum Twin\n  Both(Option, Option)\nend\n\n'
     + main_with("  t = Twin.Both(Option.Some(1), Option.None)\n  case t\n"
                 "    Twin.Both(Option.Some(a), Option.Some(a)) -> puts(a)\n    _ -> puts(0)\n  end\n", ENUMS),
     "CHECK-SHADOWED-NAME", "Option.Some(a)"),
    ("a refutable arm does not cover its variant",
     case_of(["Shape.Circle(1) -> puts(1)", "Shape.Dot -> puts(0)", "Shape.Pair(_, _) -> puts(2)",
              "Shape.Boxed(_) -> puts(3)"]), "CHECK-NON-EXHAUSTIVE-CASE", Starts("case shape")),
    ("nested Result patterns cover a Result of a Result",
     main_with("  r: Result[Result[Int]] = ok(ok(1))\n  case r\n    ok(ok(n)) -> puts(n)\n"
               "    ok(error(_)) -> puts(1)\n    error(_) -> puts(2)\n  end\n"), None, None),
    ("nested patterns of an enum's payload cover the variant",
     case_of(["Shape.Boxed(Option.Some(n)) -> puts(n)", "Shape.Boxed(Option.None) -> puts(1)", "Shape.Dot -> puts(0)",
              "Shape.Circle(_) -> puts(2)", "Shape.Pair(_, _) -> puts(3)"]), None, None),
    ("nested patterns over two payload slots cover every pair",
     'enum Twin\n  Both(Option, Option)\nend\n\n'
     + main_with("  t = Twin.Both(Option.None, Option.None)\n  case t\n"
                 "    Twin.Both(Option.Some(_), _) -> puts(1)\n    Twin.Both(_, Option.Some(_)) -> puts(2)\n"
                 "    Twin.Both(Option.None, Option.None) -> puts(3)\n  end\n", ENUMS), None, None),
    ("nested patterns that miss a variant are not exhaustive",
     main_with("  r: Result[Result[Int]] = ok(ok(1))\n  case r\n    ok(ok(n)) -> puts(n)\n"
               "    error(_) -> puts(2)\n  end\n"), "CHECK-NON-EXHAUSTIVE-CASE", Starts("case r")),
    ("nested patterns that miss a pair are not exhaustive",
     'enum Twin\n  Both(Option, Option)\nend\n\n'
     + main_with("  t = Twin.Both(Option.None, Option.None)\n  case t\n"
                 "    Twin.Both(Option.Some(_), _) -> puts(1)\n"
                 "    Twin.Both(Option.None, Option.None) -> puts(3)\n  end\n", ENUMS),
     "CHECK-NON-EXHAUSTIVE-CASE", Starts("case t")),
    ("a guarded nested arm covers nothing",
     main_with("  r: Result[Result[Int]] = ok(ok(1))\n  case r\n    ok(ok(n)) if n > 0 -> puts(n)\n"
               "    ok(error(_)) -> puts(1)\n    error(_) -> puts(2)\n  end\n"),
     "CHECK-NON-EXHAUSTIVE-CASE", Starts("case r")),
    ("a refutable arm may be followed by the same variant",
     case_of(["Shape.Circle(1) -> puts(1)", "Shape.Circle(1) -> puts(8)", "Shape.Circle(n) -> puts(n)",
              "Shape.Dot -> puts(0)", "Shape.Pair(_, _) -> puts(2)", "Shape.Boxed(_) -> puts(3)"]), None, None),
    ("an arm with only names covers its variant, so the next arm of it is unreachable",
     case_of(["Shape.Circle(n) -> puts(n)", "Shape.Circle(1) -> puts(1)", "_ -> puts(0)"]),
     "CHECK-UNREACHABLE-CASE-ARM", Starts("Shape.Circle(1) -> puts(1)")),
    ("a top-level name is still not a pattern",
     case_of(["n -> puts(n)"]), "PARSE-UNEXPECTED-TOKEN", "n"),
    ("a pattern with empty parentheses",
     case_of(["Shape.Boxed(Option.Some()) -> puts(0)", "_ -> puts(1)"]), "PARSE-UNEXPECTED-TOKEN", ")"),
    ("a minus sign that no number follows in a payload position",
     case_of(["Shape.Circle(-x) -> puts(0)", "_ -> puts(1)"]), "PARSE-UNEXPECTED-TOKEN", "-"),
    ("a guard needs a condition",
     case_of(["Shape.Dot if -> puts(0)", "_ -> puts(1)"]), "PARSE-UNEXPECTED-TOKEN", "->"),
    ("an arm after a guarded arm of a case that is the body of an arm",
     main_with("  n = 3\n  case n\n    1 ->\n      case n\n        _ if n > 5 -> puts(0)\n"
               "        _ -> puts(1)\n      end\n    _ -> puts(2)\n  end\n"), None, None),
    # Several patterns in one arm.
    ("an arm of several patterns covers each variant it names",
     case_of(["Shape.Dot, Shape.Circle(_) -> puts(0)", "Shape.Pair(_, _), Shape.Boxed(_) if 1 > 2 -> puts(1)",
              "Shape.Pair(_, _), Shape.Boxed(_) -> puts(2)"]), None, None),
    ("an arm of several patterns binds no names",
     case_of(["Shape.Dot, Shape.Circle(r) -> puts(0)", "_ -> puts(1)"]), "CHECK-CASE-ARM-BINDING",
     "Shape.Dot, Shape.Circle(r)"),
    ("a pattern that an earlier arm covers is unreachable at its own span",
     case_of(["Shape.Dot -> puts(0)", "Shape.Circle(_), Shape.Dot -> puts(1)", "_ -> puts(2)"]),
     "CHECK-UNREACHABLE-CASE-ARM", "Shape.Dot"),
    ("a literal repeated in one arm is a duplicate at its own span",
     main_with("  n = 3\n  case n\n    1, 2, 1 -> puts(1)\n    _ -> puts(2)\n  end\n"),
     "CHECK-UNREACHABLE-CASE-ARM", "1"),
    ("a variant repeated in one arm is a duplicate at its own span",
     case_of(["Shape.Circle(_), Shape.Dot, Shape.Dot -> puts(0)", "_ -> puts(1)"]), "CHECK-UNREACHABLE-CASE-ARM",
     "Shape.Dot"),
    ("a pattern after a catch-all of the same arm is unreachable",
     main_with("  n = 3\n  case n\n    _, 1 -> puts(1)\n  end\n"), "CHECK-UNREACHABLE-CASE-ARM", "1"),
    ("each pattern of an arm has the type of the value",
     main_with("  n = 3\n  case n\n    1, \"a\" -> puts(1)\n    _ -> puts(2)\n  end\n"), "CHECK-PATTERN-TYPE",
     '"a"'),
    ("the patterns of an arm stay on its line",
     main_with("  n = 3\n  case n\n    1,\n      2 -> puts(1)\n    _ -> puts(2)\n  end\n"),
     "PARSE-UNEXPECTED-TOKEN", Starts("\n")),
    ("patterns split over lines after an arm with a one-line body",
     main_with("  n = 3\n  case n\n    0 -> puts(0)\n    1,\n      2 -> puts(1)\n    _ -> puts(2)\n  end\n"),
     "PARSE-UNEXPECTED-TOKEN", Starts("\n")),
    # A case that gives a value: after `=`, `+=` or `return`, and as the last line of a block.
    ("a case gives the value of an assignment, an annotated assignment and a compound assignment",
     main_with("  n = 3\n  a = case n\n    3 ->\n      base = n * 2\n      base + 1\n    _ -> 0\n  end\n"
               "  b: Int = case n\n    _ -> a\n  end\n  b += case a\n    7 -> 1\n    _ -> 2\n  end\n  puts(b)\n"),
     None, None),
    ("a case gives the value of a return, over an enum, with a payload name in an arm",
     main_with("  puts(size(Shape.Dot))\n", ENUMS + 'def size(shape: Shape) -> Int\n  return case shape\n'
               '    Shape.Circle(r) -> r\n    Shape.Pair(a, b) -> a + b\n    _ -> 0\n  end\nend\n\n'), None, None),
    ("a case on the last line of a block gives the value of the block",
     main_with("  names = [Shape.Dot, Shape.Circle(1)].map do |shape|\n    case shape\n      Shape.Dot -> \"dot\"\n"
               "      _ -> \"other\"\n    end\n  end\n  puts(names)\n"), None, None),
    ("a case on the last line of a block with no value stays a statement, whatever its arms end with",
     main_with("  [1, 2].each do |n|\n    case n\n      1 -> puts(\"a\")\n      _ -> puts(2)\n    end\n  end\n"),
     None, None),
    ("the arms of a case that gives a value have one type, reported at the arm's last expression",
     main_with("  x = case 1\n    1 -> \"a\"\n    _ ->\n      puts(\"other\")\n      2\n  end\n  puts(x)\n"),
     "CHECK-TYPE-MISMATCH", "2"),
    ("the arms agree with the annotation of the assignment",
     main_with("  x: Int = case 1\n    1 -> \"a\"\n    _ -> 2\n  end\n  puts(x)\n"), "CHECK-TYPE-MISMATCH", '"a"'),
    ("the arms agree with the result of the function after return",
     'def f(n: Int) -> String\n  return case n\n    1 -> "a"\n    _ -> n\n  end\nend\n\n'
     + main_with("  puts(f(1))\n", ""), "CHECK-TYPE-MISMATCH", "n"),
    ("a case that ends a block of unknown result stays a statement when an arm is Void",
     main_with("  n = 1\n  t = Task.spawn do\n    case n\n      1 -> puts(\"a\")\n      _ -> compute()\n    end\n  end\n"
               "  Task.await(t)\n  u = Task.spawn do\n    case n\n      1 -> compute()\n      _ -> puts(\"a\")\n    end\n"
               "  end\n  Task.await(u)\n", "def compute() -> Int\n  return 5\nend\n\n"), None, None),
    ("a Void arm beside arms of two types of a case that ends a block of unknown result makes the block Void",
     main_with("  n = 1\n  t: Task[Void] = Task.spawn do\n    case n\n      1 -> 1\n      2 -> \"s\"\n      _ -> puts(\"z\")\n"
               "    end\n  end\n  Task.await(t)\n"), None, None),
    ("a case that ends a block of unknown result gives its value when the arms agree",
     main_with("  n = 1\n  t = Task.spawn do\n    case n\n      1 -> compute()\n      _ -> 2\n    end\n  end\n"
               "  ints: List[Task[Int]] = [t]\n  puts(ints.size)\n", "def compute() -> Int\n  return 5\nend\n\n"),
     None, None),
    ("a block of unknown result with a case of Int arms is a Task[Int], not a Task[Void]",
     main_with("  n = 1\n  t = Task.spawn do\n    case n\n      1 -> compute()\n      _ -> 2\n    end\n  end\n"
               "  voids: List[Task[Void]] = [t]\n  puts(voids.size)\n", "def compute() -> Int\n  return 5\nend\n\n"),
     "CHECK-TYPE-MISMATCH", "t"),
    ("the arms of a case on the last line of a block have one type",
     main_with("  xs = [1, 2].map do |n|\n    case n\n      1 -> \"a\"\n      _ -> 2\n    end\n  end\n  puts(xs)\n"),
     "CHECK-TYPE-MISMATCH", "2"),
    # An if with else on the last line of a block gives its value, as a case does.
    ("an if with else that ends a map block gives its value (#2451)",
     main_with('  xs = ["a", "b"].map do |w|\n    if w == "a"\n      w.upcase\n    else\n      w\n    end\n  end\n'
               '  puts(xs.join(","))\n'), None, None),
    ("an if that ends a block that may be Void gives its value (#2457)",
     tail_if_task("Task[Int]", "compute()", "compute()"), None, None),
    ("so the task is no Task[Void]",
     tail_if_task("Task[Void]", "compute()", "compute()"), "CHECK-TYPE-MISMATCH", "t"),
    ("the same in the block of a generic function that takes any result",
     tail_if("t: Task[Int] = start", "compute()", "compute()",
             "def compute() -> Int = 5\n\ndef start[T](f: Fn[Int, T]) -> Task[T]\n  Task.spawn do f.call(1) end\nend\n\n",
             "  _ = t\n"), None, None),
    ("a nested if and a nested case give their value there",
     tail_if_task("Task[Int]", "case n\n        2 -> compute()\n        _ -> 7\n      end",
                  "if n < 0\n        1\n      else\n        2\n      end"), None, None),
    ("a return and a last expression give one type there, and an expression is the value beside it",
     tail_if_task("Task[Int]", "return 1", "compute()"), None, None),
    ("a return of another type than the branch before it",
     tail_if_task("Task[Int]", "compute()", 'return "s"'), "CHECK-TYPE-MISMATCH", '"s"'),
    ("a branch that is Void beside a return with a value",
     tail_if_task("Task[Int]", "puts(1)", "return 5"), "CHECK-TYPE-MISMATCH", "puts(1)"),
    ("a return with no value makes the block Void",
     tail_if_task("Task[Void]", "compute()", "return"), None, None),
    ("the branches there have one type",
     tail_if_task("Task[Int]", "compute()", '"s"'), "CHECK-TYPE-MISMATCH", '"s"'),
    ("a Void branch in a nested if makes the block Void, whatever the other types are",
     tail_if_task("Task[Void]", "if n > 5\n        compute()\n      else\n        puts(1)\n      end", '"s"'), None, None),
    ("so does a nested if without else",
     tail_if_task("Task[Void]", "if n > 5\n        compute()\n      end", '"s"'), None, None),
    ("a branch whose value does not fit the one before it is only dropped beside a Void one",
     tail_if_task("Task[Void]", "[1]", 'if n < 0\n        ["a"]\n      else\n        puts(1)\n      end'), None, None),
    ("a value dropped beside a Void branch is not used",
     tail_if_task("Task[Void]", '"a".upcase', "puts(1)"), "CHECK-UNUSED-VALUE", '"a".upcase'),
    ("a Result dropped beside a Void branch in a nested if is not used",
     tail_if_task("Task[Void]", "if n > 5\n        ok(1)\n      else\n        puts(1)\n      end", "compute()"),
     "CHECK-UNUSED-RESULT", "ok(1)"),
    ("a Result in every branch is the value of the task",
     tail_if_task("Task[Result[Int]]", 'error("no")', "ok(2)"), None, None),
    ("an if that ends an each block drops the values of its branches",
     tail_if("[1].each", "compute()", "compute()", "def compute() -> Int = 5\n\n"), None, None),
    ("a Result dropped in an each block is not used",
     tail_if("[1].each", "ok(1)", "ok(2)"), "CHECK-UNUSED-RESULT", "ok(1)"),
    ("every branch returns the value of a map block",
     tail_if("xs: List[Int] = [1].map", "return 1", "return 2", "", "  _ = xs\n"), None, None),
    ("none and some(...) in the branches of a map block",
     tail_if("xs: List[Optional[Int]] = [1].map", "none", "some(n)", "", "  _ = xs\n"), None, None),
    ("the block of a generic function that takes a list of any type gives its value",
     tail_if("xs: List[Int] = lists", "[n]", "[0]", "def lists[T](f: Fn[Int, List[T]]) -> List[T] = f.call(1)\n\n",
             "  _ = xs\n"), None, None),
    ("map of a range takes a last if whose branches are Void",
     tail_if("_ = (1..2).map", "puts(1)", "puts(2)"), None, None),
    ("map of an Optional takes a last if whose branches are Void",
     tail_if("_ = some(1).map", "puts(1)", "puts(2)"), None, None),
    ("a branch without a value in a map block",
     tail_if("_ = [1].map", "puts(1)", "2"), "CHECK-VOID-VALUE", "puts(1)"),
    ("an if that ends a block with no value is a statement, so a value there is not used",
     tail_if("[1].each", '"a".upcase', "puts(n)"), "CHECK-UNUSED-VALUE", '"a".upcase'),
    ("the branches of an if that ends a block have one type",
     tail_if("_ = [1].map", '"a"', "7"), "CHECK-TYPE-MISMATCH", "7"),
    ("a Void arm of a case in a block with a known result",
     main_with("  n = [1].reduce(0) do |sum, x|\n    case x\n      1 -> sum\n      _ -> puts(x)\n    end\n  end\n  puts(n)\n"),
     "CHECK-TYPE-MISMATCH", "puts(x)"),
    ("a branch gives the result that the call wants",
     tail_if("_ = [1].select", "true", "puts(2)"), "CHECK-TYPE-MISMATCH", "puts(2)"),
    ("an if without else gives no value to its block",
     tail_if("_ = [1].select", "true"), "CHECK-MISSING-RETURN", Starts("do |n|")),
    ("a branch that ends in a statement gives no value to its block",
     tail_if("_ = [1].select", "true", "m = n\n      _ = m"), "CHECK-MISSING-RETURN", Starts("do |n|")),
    ("a case that gives a value must be exhaustive",
     case_value_of(["Shape.Dot -> 1", "Shape.Circle(_) -> 2"]), "CHECK-NON-EXHAUSTIVE-CASE", Starts("case shape")),
    ("an arm of a case that gives a value ends with an expression",
     case_value_of(["Shape.Dot -> 1", "_ ->\n      y = 2"]), "CHECK-CASE-ARM-VALUE", Starts("y = 2")),
    ("an arm of a case that gives a value is not empty",
     case_value_of(["Shape.Dot -> 1", "_ ->"]), "CHECK-CASE-ARM-VALUE", Starts("_ ->")),
    ("a case is still not an expression as an argument",
     main_with("  puts(case 1\n    _ -> 2\n  end)\n"), "PARSE-UNEXPECTED-TOKEN", "case"),
    ("a case is still not an operand",
     main_with("  x = 1 + case 1\n    _ -> 2\n  end\n  puts(x)\n"), "PARSE-UNEXPECTED-TOKEN", "case"),
]

# (title, program, expected lines): the program runs and prints these.
RUNS = [
    ("a case gives a value after =, += and return, and as the last line of a block",
     ENUMS + 'def label(shape: Shape) -> String\n  return case shape\n    Shape.Circle(r) if r > 100 -> "big"\n'
     '    Shape.Circle(_) -> "circle"\n    Shape.Pair(a, b) ->\n      sum = a + b\n      "pair #{sum}"\n'
     '    _ -> "other"\n  end\nend\n\n'
     + main_with("  r: Result[Int] = Result.Err(\"boom\")\n  text = case r\n    ok(n) -> \"ok #{n}\"\n"
                 "    error(m) -> \"failed: #{m}\"\n  end\n  puts(text)\n  total = 1\n  total += case text\n"
                 "    \"x\" -> 10\n    _ -> 20\n  end\n  puts(total)\n"
                 "  shapes = [Shape.Circle(500), Shape.Circle(1), Shape.Pair(1, 2), Shape.Dot]\n"
                 "  puts(shapes.map do |shape| label(shape) end)\n"
                 "  puts(shapes.map do |shape|\n    case shape\n      Shape.Circle(radius) -> radius\n      _ -> 0\n    end\n  end)\n",
                 ""),
     ["failed: boom", "21", '["big", "circle", "pair 3", "other"]', "[500, 1, 0, 0]"]),
    ("only the arm that matches computes its value",
     'def noisy(n: Int) -> Int\n  puts("noisy #{n}")\n  return n\nend\n\n'
     + main_with("  x = case 2\n    1 -> noisy(1)\n    2 -> noisy(2)\n    _ -> noisy(3)\n  end\n  puts(x)\n", ""),
     ["noisy 2", "2"]),
    ("guards pick the first arm that matches and whose condition is true",
     main_with("  items = [Shape.Circle(0), Shape.Circle(7), Shape.Circle(200), Shape.Pair(3, 3), Shape.Pair(1, 2),\n"
               "           Shape.Dot]\n"
               "  for shape in items\n    case shape\n"
               "      Shape.Circle(0) -> puts(\"empty\")\n      Shape.Circle(r) if r > 100 -> puts(\"big #{r}\")\n"
               "      Shape.Circle(r) -> puts(\"circle #{r}\")\n"
               "      Shape.Pair(a, b) if a == b -> puts(\"same #{a}\")\n"
               "      Shape.Pair(a, _) -> puts(\"pair #{a}\")\n      Shape.Boxed(_) -> puts(\"boxed\")\n"
               "      Shape.Dot -> puts(\"dot\")\n    end\n  end\n"),
     ["empty", "circle 7", "big 200", "same 3", "pair 1", "dot"]),
    ("nested patterns test the tag and the literals of a payload, then bind",
     main_with("  items = [Shape.Pair(1, 5), Shape.Pair(2, 3), Shape.Boxed(Option.Some(4)),\n"
               "           Shape.Boxed(Option.Some(9)), Shape.Boxed(Option.None), Shape.Circle(2)]\n"
               "  for shape in items\n    case shape\n"
               "      Shape.Pair(1, y) -> puts(\"one then #{y}\")\n"
               "      Shape.Pair(x, 3) -> puts(\"#{x} then three\")\n"
               "      Shape.Boxed(Option.Some(9)) -> puts(\"boxed nine\")\n"
               "      Shape.Boxed(Option.Some(n)) -> puts(\"boxed #{n}\")\n"
               "      Shape.Boxed(Option.None) -> puts(\"boxed none\")\n"
               "      _ -> puts(\"other\")\n    end\n  end\n"),
     ["one then 5", "2 then three", "boxed 4", "boxed nine", "boxed none", "other"]),
    ("ok and error with nested literals and guards, and a literal Int case with a guard",
     main_with("  rs: List[Result[Int]] = [Result.Ok(0), Result.Ok(-3), Result.Ok(8), Result.Err(\"boom\"),\n"
               "                           Result.Err(\"x\")]\n"
               "  for r in rs\n    case r\n      ok(0) -> puts(\"zero\")\n      ok(n) if n < 0 -> puts(\"negative\")\n"
               "      ok(n) -> puts(\"positive #{n}\")\n      error(e) if e.message == \"boom\" -> puts(\"boom\")\n"
               "      error(m) -> puts(\"error #{m}\")\n    end\n  end\n"
               "  for n in [0, -4, 4]\n    case n\n      0 -> puts(\"zero\")\n      _ if n < 0 -> puts(\"neg\")\n"
               "      _ -> puts(\"pos\")\n    end\n  end\n", ""),
     ["zero", "negative", "positive 8", "boom", "error x", "zero", "neg", "pos"]),
    ("a guard sees names of nested patterns and runs only when the pattern matched",
     main_with("  d = Shape.Boxed(Option.Some(6))\n  case d\n"
               "    Shape.Boxed(Option.Some(n)) if 12 / n == 2 -> puts(\"half #{n}\")\n"
               "    _ -> puts(\"other\")\n  end\n"
               "  e = Shape.Boxed(Option.None)\n  case e\n"
               "    Shape.Boxed(Option.Some(n)) if 12 / n == 2 -> puts(\"half\")\n    _ -> puts(\"none\")\n  end\n"),
     ["half 6", "none"]),
    ("the scrutinee is evaluated once, and a failed guard falls through to the next arm",
     'def next_value(n: Int) -> Int\n  puts("evaluated")\n  return n\nend\n\n'
     + main_with("  case next_value(5)\n    0 -> puts(\"zero\")\n    _ if 1 > 2 -> puts(\"never\")\n"
                 "    _ -> puts(\"other\")\n  end\n", ""),
     ["evaluated", "other"]),
    ("an arm of several patterns matches when any of them does, in a statement and as a value",
     main_with("  for option in [\"ex\", \"px\", \"exat\", \"keep\"]\n    case option\n"
               "      \"ex\", \"px\" -> puts(\"ttl\")\n      \"exat\", \"pxat\" if option.size > 3 -> puts(\"at\")\n"
               "      _ -> puts(\"other\")\n    end\n  end\n"
               "  shapes = [Shape.Dot, Shape.Circle(1), Shape.Boxed(Option.Some(2)), Shape.Boxed(Option.None),\n"
               "            Shape.Pair(1, 2)]\n"
               "  puts(shapes.map do |shape|\n    case shape\n      Shape.Dot, Shape.Circle(_) -> \"small\"\n"
               "      Shape.Boxed(Option.Some(2)), Shape.Pair(1, _) -> \"two or pair\"\n      _ -> \"other\"\n"
               "    end\n  end)\n"),
     ["ttl", "ttl", "at", "other", '["small", "small", "two or pair", "other", "two or pair"]']),
]

# Several files: (title, files, code, file of the diagnostic, text the range covers).
MODULES = [
    ("a nested variant through an import alias",
     {"models.agc": "enum Option\n  Some(Int)\n  None\nend\n\nenum Shape\n  Boxed(Option)\nend\n\n",
      "root.agc": 'import Models from "models"\n\n'
                  + main_with("  s = Models.Shape.Boxed(Models.Option.Some(1))\n  case s\n"
                              "    Models.Shape.Boxed(Models.Option.Some(n)) if n > 0 -> puts(n)\n"
                              "    Models.Shape.Boxed(_) -> puts(0)\n  end\n", "")},
     None, None, None),
    ("a nested variant of an enum that the file does not import",
     {"models.agc": "enum Option\n  Some(Int)\n  None\nend\n\nenum Shape\n  Boxed(Option)\nend\n\n",
      "root.agc": 'import Models from "models"\n\n'
                  + main_with("  s = Models.Shape.Boxed(Models.Option.Some(1))\n  case s\n"
                              "    Models.Shape.Boxed(Gone.Some(n)) -> puts(n)\n    Models.Shape.Boxed(_) -> puts(0)\n"
                              "  end\n", "")},
     "CHECK-PATTERN-TYPE", "root.agc", "Gone.Some(n)"),
    ("the patterns of one arm name an imported enum, which only they use",
     {"models.agc": ("enum Shape\n  Dot\n  Circle(Int)\n  Square(Int)\nend\n\n"
                     "def make() -> Shape = Shape.Dot\n"),
      "root.agc": 'import {Shape, make} from "models"\n\n'
                  + main_with("  case make()\n    Shape.Dot, Shape.Circle(_) -> puts(1)\n"
                              "    Shape.Square(_) -> puts(2)\n  end\n", "")},
     None, None, None),
    ("a pattern of one arm that writes an import alias without its member",
     {"models.agc": "enum Shape\n  Dot\n  Circle(Int)\nend\n\n",
      "root.agc": 'import Models from "models"\n\n'
                  + main_with("  s = Models.Shape.Dot\n  case s\n    Models.Shape.Circle(_), Models.Dot -> puts(1)\n"
                              "    _ -> puts(2)\n  end\n", "")},
     "CHECK-IMPORT-NAME", "root.agc", "Models"),
]


def assert_span_covers(program, span, expected):
    seen = covered(program, span)
    if isinstance(expected, Starts):
        assert seen.startswith(expected.text), seen
    else:
        assert seen.rstrip("\n") == expected


@pytest.fixture(scope="module")
def batches(tmp_path_factory):
    """The SINGLE_FILE and the MODULES programs, each table checked by one `check` call."""
    return (check_many([case[1] for case in SINGLE_FILE], tmp_path_factory.mktemp("patterns"), "program.agc"),
            check_many([case[1] for case in MODULES], tmp_path_factory.mktemp("patterns-modules"), "root.agc"))


@pytest.mark.parametrize("case", SINGLE_FILE, ids=[case[0] for case in SINGLE_FILE])
def test_single_file_programs(case, batches):
    _, program, code, text = case
    assert_single_file_case(batches[0], program, code, text, assert_span_covers)


@pytest.mark.parametrize("case", MODULES, ids=[case[0] for case in MODULES])
def test_programs_of_several_files(case, batches):
    _, files, code, file, text = case
    assert_multi_file_case(batches[1], files, code, file, text, assert_span_covers)


@pytest.mark.parametrize(
    ("title", "program", "lines"), RUNS, ids=[case[0] for case in RUNS]
)
def test_programs_print_what_the_rules_say(title, program, lines, tmp_path):
    path = tmp_path / "run.agc"
    path.write_text(program, encoding="utf-8")
    result = run(cli() + [str(path)])
    assert (result.code, result.stdout.splitlines()) == (0, lines), result.stderr


@pytest.mark.parametrize(("program", "hint"), [
    (tail_if_task("Task[Void]", "compute()", "compute()"), "end its block with _ = value"),
    (tail_if_task("Task[Void]", "compute()", '"s"'), "_ = value"),
    ("def compute(n: Int) -> Int = n\n\ndef run(f: Fn[Int, Void]) -> Void\n  f.call(1)\nend\n\n"
     "def main() -> Void\n  run(&compute)\nend\n", "use a block that ends with _ = value"),
], ids=["a task", "a task of two types", "a function by its name"])
def test_the_help_of_a_value_where_none_is_wanted(agentica_check, program, hint):
    found = agentica_check(program)
    assert found["code"] == "CHECK-TYPE-MISMATCH"
    assert hint in found["help"]


@pytest.mark.parametrize("branches", [
    [["[1]"], ['["a"].map do |s|', "  s.upcase", "end"], ["puts(1)"]],
    [["small()"], ["show(300)"], ["puts(1)"]],
    [["[small()]"], ["[1].map do |_|", "  300", "end"], ["puts(1)"]],
    [["[some(1)]"], ["[some(with_lock do", '  "a"', "end), none]"], ["puts(1)"]],
    [["show(5)"], ["with_lock do", '  puts("a")', "end"]],
    [["[small()]"], ["with_lock do", "  3", "end"], ["puts(1)"]],
    [["small()"], ["[3, with_lock do", "  1", "end]"], ["puts(1)"]],
    [["[->(x: Int) { x }]"], ["[->(x) { x.upcase }]"], ["puts(1)"]],
], ids=["the block of a method", "a number", "a number in a block", "a none after a value", "a Void block",
        "a number of another type", "a list after a number", "a lambda"])
def test_the_type_of_a_branch_does_not_reach_the_value_of_another(agentica_check, branches):
    for order in itertools.permutations(branches):
        assert agentica_check(tail_branches(*order)) is None, order


@pytest.mark.parametrize(("kind", "first", "later"), [
    ("Task[List[Int]]", "[1]", ["xs.reduce([]) do |acc, x|", "  acc.push(x)", "end"]),
    ("Task[Map[String, Int]]", '{"a": 1}', ["xs.reduce({}) do |acc, x|", "  acc.put(x.to_s, x)", "end"]),
    ("Task[Int8]", "small()", ["[small()].reduce(0) do |a, b|", "  a + b", "end"]),
    ("Task[List[Int]]", "[1]", ["fold(xs, []) do |l|", "  l", "end"]),
    ("Task[List[List[Int]]]", "[[1]]", ["apply(-> { ok(xs.map { |x| [x] }) }).unwrap_or([])"]),
    ("Task[List[List[Int]]]", "[[1]]", ["xs.map do |x|", "  if x > 2", "    []", "  else", "    [x]", "  end", "end"]),
    ("Task[List[List[Int]]]", "[[1]]", ["xs.map do |x|", "  return [] if x > 2", "", "  [x]", "end"]),
    ("Task[List[String]]", '["a"]', ["return case n", "  0 -> []", "  _ ->", '    ["b"].map do |s|', "      s.upcase",
                                     "    end", "end"]),
    # The value needs no type, but a block in it holds an `if` with branches of two types and a Void one.
    ("Task[List[Task[Void]]]", "[Task.spawn do puts(1) end]",
     ["[Task.spawn do", "  if n > 5", "    [1]", "  elsif n > 4", '    ["a"]', "  else", "    puts(1)", "  end", "end]"]),
], ids=["reduce of []", "reduce of {}", "reduce of a number", "a generic function", "unwrap_or", "an if in a block",
        "an early return in a block", "a case after return", "an if in the block of the value"])
def test_a_value_takes_its_type_from_the_branch_before_it(agentica_check, kind, first, later):
    assert agentica_check(tail_branches([first], later, kind=kind)) is None


def test_a_try_takes_its_type_from_the_branch_before_it(agentica_check):
    program = tail_branches(["[1]"], ["try apply do", "  ok([])", "end"], kind="Lazy[List[Int]]",
                            call="(1..3).lazy.map do |k|").replace("if n == 0", "if k == 0")
    assert agentica_check(program) is None


@pytest.mark.parametrize("value", ["[]", "{}", "none", 'error("x")', "->(x) { x }"])
def test_a_value_with_no_type_of_its_own_beside_another_type_is_a_mismatch(agentica_check, value):
    assert agentica_check(tail_branches(["1"], [value]))["code"] == "CHECK-TYPE-MISMATCH"


@pytest.mark.parametrize(("first", "later", "code", "text"), [
    ("[1]", ["xs.reduce([]) do |acc, x|", "  acc.push(x + typo)", "end"], "CHECK-UNKNOWN-NAME", "typo"),
    ('{"a": 1}', ["xs.reduce({}) do |acc, x|", '  acc.put("b", typo)', "end"], "CHECK-UNKNOWN-NAME", "typo"),
    ("[1]", ["xs.reduce([]) do |acc, x|", "  acc.push(x.to_s)", "end"], "CHECK-TYPE-MISMATCH", "x.to_s"),
    ("[[1]]", ["xs.map do |x|", "  if x > 2", "    []", "  else", "    [typo]", "  end", "end"], "CHECK-UNKNOWN-NAME", "typo"),
    # The "a" may be a String beside the Void branch, so only the [] is wrong.
    ("[[1]]", ["xs.map do |x|", "  t = Task.spawn do", "    if x == 1", "      [1]", "    elsif x == 2",
               '      ["a"].map do |s| s.upcase end', "    else", "      puts(1)", "    end", "  end", "  Task.await(t)",
               "  if x > 2", "    []", "  else", "    [x]", "  end", "end"], "CHECK-EMPTY-LIST-TYPE", "[]"),
    ("[1]", ["xs.reduce([]) do |acc, x|", "  t = Task.spawn do", "    if x == 1", "      [1]", "    else", "      [typo]",
             "    end", "  end", "  Task.await(t)", "  acc.push(x)", "end"], "CHECK-UNKNOWN-NAME", "typo"),
], ids=["a name in reduce of []", "a name in reduce of {}", "a type", "a name in an if", "no second check",
        "a name with no second check"])
def test_a_value_that_needs_the_type_of_a_branch_reports_the_real_problem(agentica_check, first, later, code, text):
    program = tail_branches([first], later)
    found = agentica_check(program)
    assert (found["code"], covered(program, found["range"])) == (code, text)


@pytest.mark.parametrize(("first", "later", "code", "text"), [
    ("1", ["[]"], "CHECK-EMPTY-LIST-TYPE", "[]"),
    ("[1]", ["xs.reduce([]) do |acc, x|", "  acc.push(x.to_s)", "end"], "CHECK-EMPTY-LIST-TYPE", "[]"),
    ("[1]", ["xs.reduce([]) do |acc, x|", "  acc.push(x + typo)", "end"], "CHECK-UNKNOWN-NAME", "typo"),
    ("[[1]]", ["[[], typo]"], "CHECK-UNKNOWN-NAME", "typo"),
], ids=["another type", "another type in a block", "a name in a block", "a name"])
def test_a_value_that_needs_a_type_in_a_block_that_is_void_already(agentica_check, first, later, code, text):
    program = tail_branches([first], ["puts(1)"], later)
    found = agentica_check(program)
    assert (found["code"], covered(program, found["range"])) == (code, text)


def test_a_problem_that_the_type_of_a_branch_makes_in_a_block_is_not_reported(agentica_check):
    program = tail_branches(["[1]"], ['["a"].map do |s|', "  s.upcase", "end"])
    found = agentica_check(program)
    assert (found["code"], covered(program, found["range"]).startswith('["a"].map')) == ("CHECK-TYPE-MISMATCH", True)


def test_the_problem_of_a_value_is_its_own_and_not_the_one_of_a_type_it_need_not_have(agentica_check):
    found = agentica_check(tail_branches(["Twin(a: 1, b: 1)"], ['Twin(a: "x", b: missing)'], ["puts(1)"]))
    assert (found["code"], "missing" in found["message"]) == ("CHECK-UNKNOWN-NAME", True)


@pytest.mark.parametrize("nest", [
    lambda body, level: ["case n", "  0 -> 5", "  _ ->", f"    t{level} = Task.spawn do",
                         *("      " + line for line in body), "    end", f"    _ = t{level}", "    puts(1)", "end"],
    lambda body, _level: ["if n == 0", "  [1]", "elsif n == 1", "  [Task.spawn do",
                          *("    " + line for line in body), "  end]", "else", "  puts(1)", "end"],
], ids=["before the last expression", "in the last expression"])
def test_the_checks_of_nested_blocks_do_not_double(agentica_check, nest):
    body = ["puts(1)"]
    for level in range(40):
        body = nest(body, level)
    # Two checks of each level for each one of the level above are 2 ** 40 checks.
    assert agentica_check(main_with("  n = 1\n  t = Task.spawn do\n" + "".join(f"    {line}\n" for line in body)
                                    + "  end\n  Task.await(t)\n", "")) is None


@pytest.mark.parametrize(("program", "hint"), [
    (tail_if("_ = [1].select", '"a".start_with?("a")'), "else"),
    (tail_if_task("Task[Void]", '"a".upcase', "puts(1)"), "every branch ends with a value"),
    (tail_if("[1].each", '"a".upcase', "puts(n)"), "assign or use the result"),
])
def test_the_help_of_a_value_dropped_at_the_end_of_a_branch(agentica_check, program, hint):
    found = agentica_check(program)
    assert found["code"] == "CHECK-UNUSED-VALUE"
    assert re.search(hint, found["help"]), found["help"]


def test_nesting_depth_is_bounded_like_expressions(agentica_check):
    def deep(levels, tail=""):
        pattern = "Deep.Node(" * levels + "Deep.Leaf" + ")" * levels
        return (
            "enum Deep\n  Leaf\n  Node(Deep)\nend\n\ndef main() -> Void\n  x = Deep.Leaf\n  case x\n"
            "    " + pattern + " -> puts(1)\n" + tail + "    _ -> puts(2)\n  end\nend\n\n"
        )

    # The parser and lookahead stay iterative at the same 1000-level limit.
    assert agentica_check(deep(900)) is None
    assert agentica_check(deep(1001))["code"] == "PARSE-TOO-DEEP"
    later = "    " + "Deep.Node(" * 3000 + "Deep.Leaf" + ")" * 3000 + " -> puts(3)\n"
    assert agentica_check(deep(1, later))["code"] == "PARSE-TOO-DEEP"


def test_nested_cover_is_not_exponential_in_the_payload_slots(tmp_path):
    """Sixteen slots, each arm naming one variant in one slot: the checker answers at once, not in minutes."""
    k = 16
    arms = "".join('    Big.V(%s) -> puts("%d")\n' % (", ".join("S.A" if j == i else "_" for j in range(k)), i)
                   for i in range(k))
    program = ("enum S\n  A\n  B\n  C\nend\n\nenum Big\n  V(%s)\nend\n\n"
               "def f(x: Big) -> Void\n  case x\n%s  end\nend\n\ndef main() -> Void\nend\n"
               % (", ".join(["S"] * k), arms))
    path = tmp_path / "big.agc"
    path.write_text(program, encoding="utf-8")
    started = time.monotonic()
    result = run(cli() + ["--json", "check", str(path)])
    took = time.monotonic() - started
    assert json.loads(result.stderr)["code"] == "CHECK-NON-EXHAUSTIVE-CASE", result.stderr
    assert took < 2, took
