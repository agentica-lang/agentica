"""The library of kernels of a program: compiler/aot writes the C of its marked functions, and a C compiler builds it.

tests/test_aot.py runs the kernels in a C driver, tests/test_vm_aot.py in the VM.
"""
import re

from tests.agentica_test import ROOT, TARGET_OS, WINDOWS, compile_agc, run, run_vm

VERSION = (ROOT / "VERSION").read_text(encoding="utf-8").strip()
# What `compile -o FILE.agcb` adds to the name of the file for its library.
SUFFIX = ".aot.dll" if WINDOWS else ".aot.dylib" if TARGET_OS == "darwin" else ".aot.so"
# Those of kernel_arguments in compiler/io/native_build.agc, with every warning.
FLAGS = ["-std=c11", "-ffp-contract=off", "-ffreestanding", "-fno-stack-protector", "-nostdlib", "-shared", "-Wall",
         "-Wextra", "-Werror", *([] if WINDOWS else ["-fvisibility=hidden", "-fPIC"])]
LIBS = ["-lgcc"] if WINDOWS else ["-lSystem"] if TARGET_OS == "darwin" else []


def compile_translator(folder):
    """The bytecode of compiler/aot, which writes the C."""
    return compile_agc(ROOT / "compiler" / "aot" / "aot.agc", folder / "aot.agcb")


def program(*functions, main="  puts(1)\n"):
    return "@Native(pure, file)\n\n" + "\n".join(functions) + "\ndef main() -> Void\n%send\n" % main


class Library:
    """The bytecode of a program and the library of its kernels, with `edit` (old, new) made in the C."""

    def __init__(self, translator, folder, source, cc, flags, edit, version):
        path = folder / "program.agc"
        path.write_text(source, encoding="utf-8", newline="\n")
        output = run_vm(translator, args=["--stdlib=%s" % (ROOT / "stdlib"), "--version=%s" % version, "--c", path]).stdout
        assert "#define AGC_AOT_GENERATED" in output, output
        self.entered = {name: int(index) for index, name in re.findall(r'^entered fn(\d+) "(.*)"$', output, re.M)}
        text = output[output.index("#define"):]
        assert edit[0] in text, text
        (folder / "program.c").write_text(text.replace(*edit), encoding="utf-8", newline="\n")
        self.bytecode = compile_agc(path, folder / "program.agcb")
        # Beside the .agcb, where `agentica run` looks for it.
        self.library = folder / ("program.agcb" + SUFFIX)
        made = run([cc, *FLAGS, *flags, "-I", ROOT / "vm", "-o", self.library, folder / "program.c", *LIBS])
        assert made.code == 0, made.stderr


GIVES_UP = program("""\
def ratio(a: Int, b: Int) -> Int
  total = 0
  for i in 0...a
    total += i / (b - i)
  end

  total
end
""", """\
def nested(n: Int, bad: Int) -> Int
  total = 0
  for i in 0...n
    for j in 0..i
      total += j * i / (bad - i)
    end
  end

  total
end
""", """\
def callee(n: Int, bad: Int) -> Int
  total = 0
  for i in 0...n
    total += ratio(i, bad) + deep(i % 5)
  end

  total
end
""", """\
def deep(n: Int) -> Int
  return 1 if n <= 0

  deep(n - 1) + 1
end
""", """\
def passes(n: Int, bad: Int) -> Int
  total = 0
  for i in 0...n
    Task.pass()
    for j in 0..i
      total += j * i / (bad - i)
      if j % 3 == 1
        Task.pass()
      end
    end
  end

  total
end
""", """\
def ticks(n: Int, total: Int) -> Int
  return total if n == 0

  Task.pass()
  ticks(n - 1, total % 1000 * 7 + n)
end
""", """\
def even?(n: Int, total: Int) -> Int
  return total if n == 0

  odd?(n - 1, total + 1)
end
""", """\
def odd?(n: Int, total: Int) -> Int
  left = n - 1
  return -total if n == 0

  even?(left, total + 9223372036854775807 / (total + 1) / 1000)
end
""", """\
def fails_last(n: Int, by: Int) -> Int
  return 1 / by if n == 0

  fails_last(n - 1, by)
end
""", """\
def fails_here(n: Int, by: Int) -> Int
  return 1 / by if n == 0

  fails_there(n - 1, by)
end
""", """\
def fails_there(n: Int, by: Int) -> Int
  return 2 / by if n == 0

  fails_here(n - 1, by)
end
""", """\
def enters_circle(n: Int) -> Int
  total = 0
  for i in 0...n
    total += even?(i, 0) % 10
  end

  total
end
""", """\
def simple(n: Int) -> Int
  total = 0
  for i in 0...n
    total += i % 7
  end

  total
end
""", """\
def then_call(n: Int) -> Int
  total = 0
  for i in 0...3
    total += i
  end

  total + simple(n)
end
""", """\
def then_tail(n: Int) -> Int
  total = 0
  for i in 0...3
    total += i
  end

  simple(n + total)
end
""", """\
def only_calls(n: Int) -> Int = simple(n) + 1
""", """\
def ca(n: Int, total: Int) -> Int
  return total if n == 0

  cb(n, total)
end
""", """\
def cb(n: Int, total: Int) -> Int
  for i in 0...n
    total += i % 7
  end

  ca(0, total)
end
""")


def many_locals():
    lines = ["  v%d = n + %d" % (at, at) for at in range(120)] + ["  if d > 0", "    v0 = locals(n, d - 1)", "  end", ""]
    lines += ["  total = 0"] + ["  total += v%d" % at for at in range(120)] + ["  total % 1000"]
    return "def locals(n: Int, d: Int) -> Int\n%s\nend\n" % "\n".join(lines)


# What a C compiler could turn into data with addresses or a call of its library, beside the kernels of GIVES_UP: a jump
# table, constants of Float, a search and a large frame.
BARE = GIVES_UP.replace("def main()", """\
def arms(n: Int) -> Int
  total = 0
  for i in 0...n
    case i %% 16
%s      _ -> total = total %% 1000003
    end
  end

  total
end

def floats(n: Int) -> Float
  total = 0.1
  for i in 0...n
    total = total * 0.99999 + i.to_f / 3.3 - 1.0e-9
  end

  total
end

def lines(data: Bytes) -> Int
  at = 0
  while at < data.size
    at = data.index(10, at).unwrap! + 1
  end

  at
end

%s
def main()""" % ("".join("      %d -> total = total %s\n" % (at, ["* 3 + 1", "- 17", "+ i * %d" % at, "/ 2"][at % 4])
                         for at in range(15)), many_locals())).replace("  puts(1)\n", """\
  puts(arms(5000))
  puts(floats(5000))
  puts(lines("a\\n\\nbc\\n".bytes))
  puts(locals(3, 500))
""")
