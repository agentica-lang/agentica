"""Host modules (`host module Name ... end`) through `agentica --json check` and `compile`."""
import json

from tests.agentica_test import cli, run
from tests.spec_support import Batch, check_diagnostic


def write_agc(tmp_path, name, text):
    path = tmp_path / name
    path.write_text(text, encoding="utf-8")
    return str(path)


def check_file(path):
    return run(cli() + ["--json", "check", path])


def compile_file(path, out_path):
    return run(cli() + ["--json", "compile", path, "-o", out_path])


def code_of(problem):
    assert problem is not None, "expected a diagnostic"
    return problem["code"]


def diag_code(result):
    assert result.code == 1, result.stdout + result.stderr
    return json.loads(result.stderr.strip().split("\n")[-1])["code"]


BATCH = Batch("program.agc")
table = BATCH.table
checked = BATCH.fixture()

VALID = """struct Config
  baud: Int
end

enum Parity
  None
  Even
end

## Serial port host module.
host module Serial
  ## An open serial port handle.
  resource Port

  ## Opens a serial port.
  def open(port: Int, config: Config, parity: Parity) -> Result[Port]
  def write(port: Port, data: Bytes) -> Result[Int]
  def read(port: Port, n: Int, timeout_ms: Int) -> Result[Bytes]
  def close(port: Port) -> Void
  def ping(a: Int8, b: Int16, c: Int32, d: UInt8, e: UInt16, f: UInt32, g: UInt64, h: Float32) -> Optional[List[String]]
  def tags(m: Map[String, Int]) -> Map[Bytes, Bool]
end

def main() -> Void
  r = Serial.open(0, Config(baud: 115200), Parity.None)
  case r
    ok(p) ->
      _ = Serial.write(p, "hi".bytes)
      _ = Serial.read(p, 4, 100)
      Serial.close(p)
    error(_) -> nil
  end
  _ = Serial.ping(1, 2, 3, 4, 5, 6, 7, 1.5)
  _ = Serial.tags({"a": 1})
end
"""


def test_valid_host_module_and_calls_check(tmp_path):
    assert check_diagnostic(VALID, tmp_path) is None


def test_empty_host_module_checks(tmp_path):
    text = "host module Empty\nend\n\ndef main() -> Void\nend\n"
    assert check_diagnostic(text, tmp_path) is None


def test_imported_and_reexported_host_module_checks(tmp_path):
    write_agc(
        tmp_path,
        "serial.agc",
        """host module Serial
  resource Port

  def open(id: Int) -> Result[Port]
  def close(port: Port) -> Void
end
""",
    )
    write_agc(
        tmp_path,
        "facade.agc",
        """import {Serial} from "./serial"

export Serial.open
export Serial.Port
""",
    )
    prog = """import Board from "./serial"
import {open, Port} from "./facade"

def use_port(p: Port) -> Void
  Board.Serial.close(p)
end

def main() -> Void
  case open(0)
    ok(p) -> use_port(p)
    error(_) -> nil
  end
end
"""
    assert check_file(write_agc(tmp_path, "program.agc", prog)).code == 0


def test_call_type_mismatch_and_arity(tmp_path):
    base = """host module Serial
  def open(id: Int) -> Int
end

def main() -> Void
  %s
end
"""
    assert code_of(check_diagnostic(base % '_ = Serial.open("bad")', tmp_path)) == "CHECK-TYPE-MISMATCH"
    assert code_of(check_diagnostic(base % "_ = Serial.open(1, 2)", tmp_path)) == "CHECK-ARITY"


def _host_parse_program(body, code):
    return f"host module Serial\n  {body}\nend\n\ndef main() -> Void\nend\n"


@table("body, code", [
    ("def f() -> Int = 1", "PARSE-HOST-MODULE"),
    ("def f() -> Int\n    return 1\n  end", "PARSE-HOST-MODULE"),
    ("def f(x: Int = 1) -> Void", "PARSE-HOST-MODULE"),
    ("def f[T](x: T) -> T", "PARSE-HOST-MODULE"),
    ("compute def f() -> Void", "PARSE-HOST-MODULE"),
    ("def f(x: Int, ...) -> Void", "PARSE-HOST-MODULE"),
    ("def f(out x: Int) -> Void", "PARSE-HOST-MODULE"),
    ("resource Port, free: close_port", "PARSE-HOST-MODULE"),
    ("struct Pair\n    x: Int\n  end", "PARSE-HOST-MODULE"),
    ("enum Mode\n    A\n  end", "PARSE-HOST-MODULE"),
    ("type Num = Int", "PARSE-HOST-MODULE"),
    ("private", "PARSE-HOST-MODULE"),
], _host_parse_program)
def test_parse_host_module_rejections(checked, body, code):
    text = _host_parse_program(body, code)
    assert code_of(checked(text)) == code


def test_host_module_not_allowed_inside_module_or_def(tmp_path):
    in_mod = "module Outer\n  host module Serial\n  end\nend\n\ndef main() -> Void\nend\n"
    assert code_of(check_diagnostic(in_mod, tmp_path)) == "PARSE-UNEXPECTED-TOKEN"

    in_def = "def main() -> Void\n  host module Serial\n  end\nend\n"
    assert code_of(check_diagnostic(in_def, tmp_path)) == "PARSE-UNEXPECTED-TOKEN"


def test_host_module_blank_line_and_lowercase_name(tmp_path):
    no_blank = "host module Serial\nend\ndef main() -> Void\nend\n"
    assert code_of(check_diagnostic(no_blank, tmp_path)) == "PARSE-MISSING-BLANK-LINE"

    lower = "host module serial\nend\n\ndef main() -> Void\nend\n"
    assert code_of(check_diagnostic(lower, tmp_path)) == "PARSE-UNEXPECTED-TOKEN"


def _host_type_program(sig, code):
    return f"""extern "libc.so.6"
  resource ExtRes, free: free
end

struct Box[T]
  value: T
end

struct BadStruct
  cb: Fn[Int, Int]
end

enum BadEnum
  Wrap(Task[Int])
end

host module Serial
  {sig}
end

def main() -> Void
end
"""


@table("sig, code", [
    ("def f(cb: Fn[Int, Int]) -> Void", "CHECK-HOST-TYPE"),
    ("def f() -> Fn[Int, Int]", "CHECK-HOST-TYPE"),
    ("def f(p: C.Pointer) -> Void", "CHECK-HOST-TYPE"),
    ("def f(x: Lazy[Int]) -> Void", "CHECK-HOST-TYPE"),
    ("def f(t: Task[Int]) -> Void", "CHECK-HOST-TYPE"),
    ("def f(c: Channel[Int]) -> Void", "CHECK-HOST-TYPE"),
    ("def f(s: Set[Int]) -> Void", "CHECK-HOST-TYPE"),
    ("def f(m: Map[Float, Int]) -> Void", "CHECK-MAP-KEY-TYPE"),
    ("def f(b: Box[Int]) -> Void", "CHECK-HOST-TYPE"),
    ("def f(h: BadStruct) -> Void", "CHECK-HOST-TYPE"),
    ("def f(e: BadEnum) -> Void", "CHECK-HOST-TYPE"),
    ("def f(x: ExtRes) -> Void", "CHECK-HOST-TYPE"),
    ("def f(x: Void) -> Void", "CHECK-VOID-TYPE"),
], _host_type_program)
def test_check_host_type_rejections(checked, sig, code):
    text = _host_type_program(sig, code)
    assert code_of(checked(text)) == code


def test_resource_opaque_restrictions(tmp_path):
    header = """host module Serial
  resource Port

  def open() -> Port
end
"""
    assert code_of(check_diagnostic(header + "\ndef main() -> Void\n  a = Serial.open()\n  b = Serial.open()\n  _ = a == b\nend\n", tmp_path)) == "CHECK-TYPE-MISMATCH"
    assert code_of(check_diagnostic(header + '\ndef main() -> Void\n  a = Serial.open()\n  _ = "#{a}"\nend\n', tmp_path)) == "CHECK-TYPE-MISMATCH"
    assert code_of(check_diagnostic(header + "\ndef main() -> Void\n  a = Serial.open()\n  _ = JSON.encode(a)\nend\n", tmp_path)) == "CHECK-NOT-ENCODABLE"
    assert code_of(check_diagnostic(header + '\ndef main() -> Void\n  _ = JSON.decode("{}", Serial.Port)\nend\n', tmp_path)) == "CHECK-NOT-DECODABLE"
    assert code_of(check_diagnostic(header + "\ndef main() -> Void\n  _ = Serial.Port()\nend\n", tmp_path)) == "CHECK-UNKNOWN-TYPE"
    assert code_of(check_diagnostic(header + "\ndef main() -> Void\n  a = Serial.open()\n  Native.close(a)\nend\n", tmp_path)) == "CHECK-TYPE-MISMATCH"


def test_host_module_redefined_name_program_wide(tmp_path):
    write_agc(tmp_path, "a.agc", "host module Serial\n  def a() -> Void\nend\n")
    prog = 'import {Serial} from "./a"\n\nhost module Serial\n  def b() -> Void\nend\n\ndef main() -> Void\n  Serial.a()\nend\n'
    assert diag_code(check_file(write_agc(tmp_path, "program.agc", prog))) == "CHECK-REDEFINED-NAME"

    same_file = "host module Serial\nend\n\nhost module Serial\nend\n\ndef main() -> Void\nend\n"
    assert code_of(check_diagnostic(same_file, tmp_path)) == "CHECK-REDEFINED-NAME"

    builtin_name = "host module File\nend\n\ndef main() -> Void\nend\n"
    assert code_of(check_diagnostic(builtin_name, tmp_path)) == "CHECK-REDEFINED-NAME"


def test_host_module_decl_order(tmp_path):
    inner_order = "host module Serial\n  def open() -> Void\n  resource Port\nend\n\ndef main() -> Void\nend\n"
    assert code_of(check_diagnostic(inner_order, tmp_path)) == "CHECK-DECL-ORDER"

    outer_order = "def main() -> Void\nend\n\nhost module Serial\nend\n"
    assert code_of(check_diagnostic(outer_order, tmp_path)) == "CHECK-DECL-ORDER"


def test_compile_host_call_fails_with_lower_host_module(tmp_path):
    prog = write_agc(tmp_path, "program.agc", "host module Serial\n  def open() -> Int\nend\n\ndef main() -> Void\n  _ = Serial.open()\nend\n")
    out = str(tmp_path / "out.agcb")
    assert diag_code(compile_file(prog, out)) == "LOWER-HOST-MODULE"

    unused = write_agc(tmp_path, "unused.agc", "host module Serial\n  def open() -> Int\nend\n\ndef main() -> Void\nend\n")
    assert compile_file(unused, out).code == 0
