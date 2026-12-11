"""Host modules (`host module Name ... end`) through `agentica --json check` and `compile`."""
import json
import re
from pathlib import Path

from tests.agentica_test import ROOT, cli, run
from tests.spec_support import Batch, assert_rule, check_diagnostic, covered


def write_agc(tmp_path, name, text):
    path = tmp_path / name
    path.write_text(text, encoding="utf-8")
    return str(path)


def check_file(path):
    return run(cli() + ["--json", "check", path])


def compile_file(path, out_path):
    return run(cli() + ["--json", "compile", path, "-o", out_path])


def problem_of(result):
    assert result.code == 1, result.stdout + result.stderr
    return json.loads(result.stderr.strip().split("\n")[-1])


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
    prog_path = write_agc(tmp_path, "program.agc", prog)
    assert check_file(prog_path).code == 0
    ran = run(cli() + [prog_path])
    assert (ran.code, ran.stdout) == (2, "")
    assert "invalid bytecode: unknown builtin: Serial.close/1" in ran.stderr


def test_call_type_mismatch_and_arity(tmp_path):
    base = """host module Serial
  def open(id: Int) -> Int
end

def main() -> Void
  %s
end
"""
    assert_rule(check_diagnostic(base % '_ = Serial.open("bad")', tmp_path), base % '_ = Serial.open("bad")', "CHECK-TYPE-MISMATCH", '"bad"')
    assert_rule(check_diagnostic(base % "_ = Serial.open(1, 2)", tmp_path), base % "_ = Serial.open(1, 2)", "CHECK-ARITY", "Serial.open(1, 2)")


def test_host_as_identifier_and_formatter_roundtrip(tmp_path):
    ident_prog = write_agc(
        tmp_path,
        "ident.agc",
        "def host() -> Int = 1\n\ndef main() -> Void\n  host = host()\n  puts(host)\nend\n",
    )
    assert check_file(ident_prog).code == 0
    ran = run(cli() + [ident_prog])
    assert (ran.code, ran.stdout) == (0, "1\n")

    fmt_text = (
        "## Serial port host module.\n"
        "host module Serial\n"
        "  ## An open serial port.\n"
        "  resource Port\n\n"
        "  ## Opens a port.\n"
        "  def open(port: Int) -> Result[Port]\n"
        "end\n\n"
        "def main() -> Void\n"
        "end\n"
    )
    fmt_path = write_agc(tmp_path, "fmt.agc", fmt_text)
    assert run(cli() + ["fmt", fmt_path]).code == 0
    once = (tmp_path / "fmt.agc").read_text(encoding="utf-8")
    assert "host module Serial\n" in once
    assert run(cli() + ["fmt", fmt_path]).code == 0
    assert (tmp_path / "fmt.agc").read_text(encoding="utf-8") == once
    assert check_file(fmt_path).code == 0


def _host_parse_program(body, code, span_text):
    return f"host module Serial\n  {body}\nend\n\ndef main() -> Void\nend\n"


@table("body, code, span_text", [
    ("def f() -> Int = 1", "PARSE-HOST-MODULE", "="),
    ("def f() -> Int\n    return 1\n  end", "PARSE-HOST-MODULE", "return"),
    ("def f(x: Int = 1) -> Void", "PARSE-HOST-MODULE", "x: Int = 1"),
    ("def f[T](x: T) -> T", "PARSE-HOST-MODULE", "["),
    ("compute def f() -> Void", "PARSE-HOST-MODULE", "compute"),
    ("def f(x: Int, ...) -> Void", "PARSE-HOST-MODULE", "..."),
    ("def f(out x: Int) -> Void", "PARSE-HOST-MODULE", "out x: Int"),
    ("resource Port, free: close_port", "PARSE-HOST-MODULE", ","),
    ("struct Pair\n    x: Int\n  end", "PARSE-HOST-MODULE", "struct"),
    ("enum Mode\n    A\n  end", "PARSE-HOST-MODULE", "enum"),
    ("type Num = Int", "PARSE-HOST-MODULE", "type"),
    ("private", "PARSE-HOST-MODULE", "private"),
], _host_parse_program)
def test_parse_host_module_rejections(checked, body, code, span_text):
    text = _host_parse_program(body, code, span_text)
    assert_rule(checked(text), text, code, span_text)


def test_host_module_not_allowed_inside_module_or_def(tmp_path):
    in_mod = "module Outer\n  host module Serial\n  end\nend\n\ndef main() -> Void\nend\n"
    assert_rule(check_diagnostic(in_mod, tmp_path), in_mod, "PARSE-UNEXPECTED-TOKEN", "host")

    in_mod_doc = "module Outer\n  ## Documented host module.\n  host module Serial\n    def open() -> Int\n  end\nend\n\ndef main() -> Void\nend\n"
    assert_rule(check_diagnostic(in_mod_doc, tmp_path), in_mod_doc, "PARSE-UNEXPECTED-TOKEN", "host")

    in_def = "def main() -> Void\n  host module Serial\n  end\nend\n"
    assert_rule(check_diagnostic(in_def, tmp_path), in_def, "PARSE-UNEXPECTED-TOKEN", "module")


def test_host_module_blank_line_lowercase_name_and_unclosed(tmp_path):
    no_blank = "host module Serial\nend\ndef main() -> Void\nend\n"
    assert_rule(check_diagnostic(no_blank, tmp_path), no_blank, "PARSE-MISSING-BLANK-LINE", "def")

    lower = "host module serial\nend\n\ndef main() -> Void\nend\n"
    assert_rule(check_diagnostic(lower, tmp_path), lower, "PARSE-UNEXPECTED-TOKEN", "serial")

    unclosed = "host module Serial\n  def open() -> Int\n"
    assert_rule(check_diagnostic(unclosed, tmp_path), unclosed, "PARSE-UNCLOSED-BLOCK", "")


def _host_type_program(sig, code, span_text):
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


@table("sig, code, span_text", [
    ("def f(cb: Fn[Int, Int]) -> Void", "CHECK-HOST-TYPE", "Fn[Int, Int]"),
    ("def f() -> Fn[Int, Int]", "CHECK-HOST-TYPE", "Fn[Int, Int]"),
    ("def f(p: C.Pointer) -> Void", "CHECK-HOST-TYPE", "C.Pointer"),
    ("def f(x: Lazy[Int]) -> Void", "CHECK-HOST-TYPE", "Lazy[Int]"),
    ("def f(t: Task[Int]) -> Void", "CHECK-HOST-TYPE", "Task[Int]"),
    ("def f(c: Channel[Int]) -> Void", "CHECK-HOST-TYPE", "Channel[Int]"),
    ("def f(s: Set[Int]) -> Void", "CHECK-HOST-TYPE", "Set[Int]"),
    ("def f(m: Map[Float, Int]) -> Void", "CHECK-MAP-KEY-TYPE", "Float"),
    ("def f(b: Box[Int]) -> Void", "CHECK-HOST-TYPE", "Box[Int]"),
    ("def f(h: BadStruct) -> Void", "CHECK-HOST-TYPE", "BadStruct"),
    ("def f(e: BadEnum) -> Void", "CHECK-HOST-TYPE", "BadEnum"),
    ("def f(x: ExtRes) -> Void", "CHECK-HOST-TYPE", "ExtRes"),
    ("def f(x: Void) -> Void", "CHECK-VOID-TYPE", "Void"),
], _host_type_program)
def test_check_host_type_rejections(checked, sig, code, span_text):
    text = _host_type_program(sig, code, span_text)
    assert_rule(checked(text), text, code, span_text)


def test_resource_opaque_restrictions(tmp_path):
    header = """host module Serial
  resource Port

  def open() -> Port
end
"""
    p_eq = header + "\ndef main() -> Void\n  a = Serial.open()\n  b = Serial.open()\n  _ = a == b\nend\n"
    assert_rule(check_diagnostic(p_eq, tmp_path), p_eq, "CHECK-TYPE-MISMATCH", "==")

    p_interp = header + '\ndef main() -> Void\n  a = Serial.open()\n  _ = "#{a}"\nend\n'
    assert_rule(check_diagnostic(p_interp, tmp_path), p_interp, "CHECK-TYPE-MISMATCH", "a")

    p_enc = header + "\ndef main() -> Void\n  a = Serial.open()\n  _ = JSON.encode(a)\nend\n"
    assert_rule(check_diagnostic(p_enc, tmp_path), p_enc, "CHECK-NOT-ENCODABLE", "a")

    p_dec = header + '\ndef main() -> Void\n  _ = JSON.decode("{}", Serial.Port)\nend\n'
    assert_rule(check_diagnostic(p_dec, tmp_path), p_dec, "CHECK-NOT-DECODABLE", "Serial.Port")

    p_ctor = header + "\ndef main() -> Void\n  _ = Serial.Port()\nend\n"
    assert_rule(check_diagnostic(p_ctor, tmp_path), p_ctor, "CHECK-UNKNOWN-TYPE", "Serial.Port()")

    p_close = header + "\ndef main() -> Void\n  a = Serial.open()\n  Native.close(a)\nend\n"
    assert_rule(check_diagnostic(p_close, tmp_path), p_close, "CHECK-TYPE-MISMATCH", "a")

    p_closed = header + "\ndef main() -> Void\n  a = Serial.open()\n  _ = Native.closed?(a)\nend\n"
    assert_rule(check_diagnostic(p_closed, tmp_path), p_closed, "CHECK-TYPE-MISMATCH", "a")


def test_host_module_redefined_name_program_wide(tmp_path):
    write_agc(tmp_path, "a.agc", "host module Serial\n  def a() -> Void\nend\n")
    prog = 'import {Serial} from "./a"\n\nhost module Serial\n  def b() -> Void\nend\n\ndef main() -> Void\n  Serial.a()\nend\n'
    p = problem_of(check_file(write_agc(tmp_path, "program.agc", prog)))
    assert (p["code"], covered(prog, p["range"])) == ("CHECK-REDEFINED-NAME", "Serial")

    same_file = "host module Serial\nend\n\nhost module Serial\nend\n\ndef main() -> Void\nend\n"
    assert_rule(check_diagnostic(same_file, tmp_path), same_file, "CHECK-REDEFINED-NAME", "Serial")

    builtin_name = "host module File\nend\n\ndef main() -> Void\nend\n"
    assert_rule(check_diagnostic(builtin_name, tmp_path), builtin_name, "CHECK-REDEFINED-NAME", "File")

    for name in ("Profile", "Native"):
        text = f"host module {name}\nend\n\ndef main() -> Void\nend\n"
        assert_rule(check_diagnostic(text, tmp_path), text, "CHECK-REDEFINED-NAME", name)


def _builtin_prefixes():
    tables = (ROOT / "compiler" / "lower" / "lower_tables.agc").read_text(encoding="utf-8")
    vm_start = tables.index("VM_BUILTINS = Set.new([")
    vm_keys = re.findall(r'"([^"]+)"', tables[vm_start:tables.index("\n])", vm_start)])
    codec_start = tables.index("CODEC_BUILTINS = Set.new([")
    codec_keys = re.findall(r'"([^"]+)"', tables[codec_start:tables.index("])", codec_start)])
    extra = re.findall(r'ENUM_(?:NAME|PARSE) = "([^"]+)"', tables)
    return sorted({k.split(".")[0] for k in vm_keys + codec_keys + extra if "." in k and not k.startswith("__")})


BUILTIN_PREFIXES = _builtin_prefixes()


def _host_builtin_prefix_program(name):
    return f"host module {name}\nend\n\ndef main() -> Void\nend\n"


@table("name", BUILTIN_PREFIXES, _host_builtin_prefix_program)
def test_host_module_rejects_every_builtin_prefix(checked, name):
    text = _host_builtin_prefix_program(name)
    assert_rule(checked(text), text, "CHECK-REDEFINED-NAME", name)


def test_host_module_decl_order(tmp_path):
    inner_order = "host module Serial\n  def open() -> Void\n  resource Port\nend\n\ndef main() -> Void\nend\n"
    assert_rule(check_diagnostic(inner_order, tmp_path), inner_order, "CHECK-DECL-ORDER", "resource Port\n")

    outer_order = "def main() -> Void\nend\n\nhost module Serial\nend\n"
    assert_rule(check_diagnostic(outer_order, tmp_path), outer_order, "CHECK-DECL-ORDER", "host module Serial\nend\n")


def test_compile_and_load_refusal_of_host_calls(tmp_path):
    call_text = (
        "host module Serial\n  def open(port: Int, baud: Int) -> Int\nend\n\n"
        'def main() -> Void\n  puts("before")\n  _ = Serial.open(baud: 115200, port: 0)\nend\n'
    )
    prog = write_agc(tmp_path, "program.agc", call_text)
    out = str(tmp_path / "out.agcb")
    assert compile_file(prog, out).code == 0

    ran_source = run(cli() + [prog])
    assert (ran_source.code, ran_source.stdout) == (2, "")
    assert "invalid bytecode: unknown builtin: Serial.open/2" in ran_source.stderr

    ran_bytecode = run(cli() + ["run", "--", out])
    assert (ran_bytecode.code, ran_bytecode.stdout) == (2, "")
    assert "invalid bytecode: unknown builtin: Serial.open/2" in ran_bytecode.stderr

    ref_text = "host module Serial\n  def open() -> Int\nend\n\ndef main() -> Void\n  f = &Serial.open\n  _ = f\nend\n"
    ref_prog = write_agc(tmp_path, "ref.agc", ref_text)
    p_ref = problem_of(compile_file(ref_prog, out))
    assert (p_ref["code"], covered(ref_text, p_ref["range"])) == ("LOWER-UNSUPPORTED", "&Serial.open")

    unused = write_agc(
        tmp_path,
        "unused.agc",
        'host module Serial\n  def open() -> Int\nend\n\ndef main() -> Void\n  puts("ok")\nend\n',
    )
    assert compile_file(unused, out).code == 0
    ran_unused = run(cli() + [unused])
    assert (ran_unused.code, ran_unused.stdout, ran_unused.stderr) == (0, "ok\n", "")


def _query(*args, cwd=None):
    result = run(cli() + ["--json"] + list(args), cwd=cwd)
    assert result.code == 0, result.stdout + result.stderr
    return json.loads(result.stdout)


def _pos(text, needle, offset=0):
    at = text.index(needle) + offset
    before = text[:at]
    line = before.count("\n") + 1
    col = at - before.rfind("\n")
    return line, col


def test_host_module_query_outline_symbol_type_at_refs_and_doc(tmp_path):
    serial = """## Serial port host module.
host module Serial
  ## An open serial port handle.
  resource Port

  ## Opens a serial port.
  def open(id: Int) -> Result[Port]
  def close(port: Port) -> Void
end
"""
    facade = """import {Serial} from "./serial"

export Serial.open
export Serial.Port
"""
    app = """import Board from "./serial"
import {open, Port} from "./facade"

def use_port(p: Board.Serial.Port) -> Port
  Board.Serial.close(p)
  p
end

def main() -> Void
  case open(0)
    ok(p) -> _ = use_port(p)
    error(_) -> nil
  end
end
"""
    write_agc(tmp_path, "serial.agc", serial)
    write_agc(tmp_path, "facade.agc", facade)
    write_agc(tmp_path, "app.agc", app)

    # outline: indexes host module, resource, and bodyless def with docs and signatures
    outlined = _query("outline", "serial.agc", cwd=tmp_path)
    mod_item = outlined["items"][0]
    assert (mod_item["kind"], mod_item["name"], mod_item["signature"], mod_item["doc"]) == (
        "module",
        "Serial",
        "host module Serial",
        "Serial port host module.",
    )
    assert [(i["kind"], i["name"], i["signature"], i["doc"]) for i in mod_item["items"]] == [
        ("resource", "Port", "resource Port", "An open serial port handle."),
        ("function", "open", "open(id: Int) -> Result[Port]", "Opens a serial port."),
        ("function", "close", "close(port: Port) -> Void", None),
    ]

    # doc: same clean signatures
    documented = _query("doc", "serial.agc", cwd=tmp_path)
    doc_mod = documented["items"][0]
    assert doc_mod["signature"] == "host module Serial"
    assert [i["signature"] for i in doc_mod["items"]] == [
        "resource Port",
        "open(id: Int) -> Result[Port]",
        "close(port: Port) -> Void",
    ]

    # symbol: resolves bare, module-qualified, and import-aliased names
    sym_mod = _query("symbol", "Serial", "app.agc", cwd=tmp_path)["matches"][0]
    assert (sym_mod["kind"], sym_mod["signature"], sym_mod["doc"]) == (
        "module",
        "host module Serial",
        "Serial port host module.",
    )
    sym_res = _query("symbol", "Board.Serial.Port", "app.agc", cwd=tmp_path)["matches"][0]
    assert (sym_res["kind"], sym_res["signature"], sym_res["doc"]) == (
        "resource",
        "resource Port",
        "An open serial port handle.",
    )
    sym_fn = _query("symbol", "Board.Serial.open", "app.agc", cwd=tmp_path)["matches"][0]
    assert (sym_fn["kind"], sym_fn["signature"], sym_fn["doc"]) == (
        "function",
        "open(id: Int) -> Result[Port]",
        "Opens a serial port.",
    )

    # type-at (hover + go-to-definition)
    line, col = _pos(serial, "Port]", 0)
    ta_res = _query("type-at", f"serial.agc:{line}:{col}", cwd=tmp_path)
    assert (ta_res["kind"], ta_res["type"]) == ("type", "Port")
    assert (ta_res["definition"]["kind"], ta_res["definition"]["signature"], ta_res["definition"]["doc"]) == (
        "resource",
        "resource Port",
        "An open serial port handle.",
    )
    assert ta_res["definition"]["name_span"]["range"]["start"] == {"line": 4, "column": 12}

    line, col = _pos(app, "Board.Serial.Port", 13)
    ta_qual_res = _query("type-at", f"app.agc:{line}:{col}", cwd=tmp_path)
    assert (ta_qual_res["kind"], ta_qual_res["type"], ta_qual_res["definition"]["file"]) == (
        "type",
        "Board.Serial.Port",
        "serial.agc",
    )

    line, col = _pos(app, "open(0)", 0)
    ta_call = _query("type-at", f"app.agc:{line}:{col}", cwd=tmp_path)
    assert (ta_call["kind"], ta_call["type"]) == ("name", "Result[Board.Serial.Port]")
    assert (ta_call["definition"]["file"], ta_call["definition"]["signature"], ta_call["definition"]["doc"]) == (
        "serial.agc",
        "open(id: Int) -> Result[Port]",
        "Opens a serial port.",
    )
    assert ta_call["definition"]["name_span"]["range"]["start"] == {"line": 7, "column": 7}

    # refs: module, resource, and function across files (by name and by position)
    refs_mod = _query("refs", "Serial", "serial.agc", "facade.agc", "app.agc", cwd=tmp_path)
    assert refs_mod["definition"]["signature"] == "host module Serial"
    assert {(r["span"]["file"], r["kind"]) for r in refs_mod["references"]} >= {
        ("facade.agc", "import"),
        ("app.agc", "qualifier"),
    }

    line, col = _pos(serial, "resource Port", 9)
    refs_port = _query("refs", f"serial.agc:{line}:{col}", "facade.agc", "app.agc", cwd=tmp_path)
    assert refs_port["definition"]["signature"] == "resource Port"
    assert {(r["span"]["file"], r["kind"]) for r in refs_port["references"]} >= {
        ("serial.agc", "type"),
        ("facade.agc", "export"),
        ("app.agc", "import"),
        ("app.agc", "type"),
    }

    line, col = _pos(serial, "def open", 4)
    refs_open = _query("refs", f"serial.agc:{line}:{col}", "facade.agc", "app.agc", cwd=tmp_path)
    assert {(r["span"]["file"], r["kind"]) for r in refs_open["references"]} >= {
        ("facade.agc", "export"),
        ("app.agc", "import"),
        ("app.agc", "call"),
    }


def test_host_diagnostics_report_spans_across_imported_modules(tmp_path):
    bad_serial = "host module Serial\n  def bad(f: Fn[Int, Int]) -> Void\nend\n"
    app = 'import {Serial} from "./serial"\n\ndef main() -> Void\n  Serial.bad { |x: Int| x }\nend\n'
    write_agc(tmp_path, "serial.agc", bad_serial)
    app_path = write_agc(tmp_path, "app.agc", app)
    diag = problem_of(check_file(app_path))
    assert (diag["code"], Path(diag["file"]), covered(bad_serial, diag["range"])) == (
        "CHECK-HOST-TYPE",
        tmp_path / "serial.agc",
        "Fn[Int, Int]",
    )
