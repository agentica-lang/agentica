import Code from "std/code"

ALL = [Code.Access.Files, Code.Access.Net, Code.Access.Run, Code.Access.Env]
# One line for each access: whether the call of each kind works.
PROBE = <<~AGC
  def main() -> Void
    puts(Dir.list(".", 1000).ok?)
    puts(TCP.listen("127.0.0.1", 0).ok?)
    puts(Process.spawn(System.executable(), ["--version"]).ok?)
    puts(System.env("PATH").ok?)
  end
AGC

def body(lines: List[String]) -> String = "def main() -> Void\n  #{lines.join("\n  ")}\nend\n"

def code_of(done: Code.Outcome) -> String
  case done.problem
    some(problem) -> problem.code
    none -> ""
  end
end

def line_of(done: Code.Outcome) -> Int
  case done.problem
    some(problem) -> problem.position.unwrap_or(Code.Position(file: "", line: 0, column: 0)).line
    none -> 0
  end
end

def entry_code(entry: Code.Entry) -> String = entry.problem&.code.unwrap_or("")

def place(entry: Code.Entry) -> String
  case entry.problem&.position
    some(at) -> "#{at.file}:#{at.line}:#{at.column}"
    none -> ""
  end
end

# The kind of the error of an entry that the session does not take.
def refusal(entry: Result[Code.Entry]) -> String
  case entry
    ok(_) -> "taken"
    error(e) -> e.kind
  end
end

def main() -> Void
  Test.run([
    Test.test("check runs nothing, and its error tells the code and the place") do
      try Code.check(body(["puts(1)"]))
      case Code.check(body(["puts(1 + \"a\")"]))
        ok(_) -> error("the check passed")
        error(e) ->
          try Test.eq(e.kind, "code.check")
          expected = {"code": "CHECK-TYPE-MISMATCH", "file": "code.agc", "line": "2", "column": "10"}
          Test.eq(e.details, expected)
      end
    end,
    Test.test("a run gives stdout, then stderr") do
      done = try Code.run(body(["IO.warn(\"late\")", "puts(1)"]))
      Test.eq(done, Code.Outcome(output: "1\nlate\n", status: 0))
    end,
    Test.test("an exit of its own is a status, not a problem") do
      done = try Code.run(body(["puts(1)", "System.exit(3)"]))
      try Test.eq(done, Code.Outcome(output: "1\n", status: 3))
      # The status of a child that the runtime ended at its limit.
      Test.eq(try Code.run(body(["System.exit(143)"])), Code.Outcome(output: "", status: 143))
    end,
    Test.test("a crash keeps the output") do
      done = try Code.run(body(["puts(1)", "puts([1][3])"]))
      try Test.eq([done.output, code_of(done)], ["1\n", "RUNTIME-INDEX-OUT-OF-RANGE"])
      Test.eq([done.status, line_of(done)], [1, 3])
    end,
    Test.test("a crash that no task saw is the problem") do
      done = try Code.run(
        <<~AGC,
        def main() -> Void
          Task.spawn(&bad)
          Task.sleep(50)
        end

        def bad() -> Void
          puts([1][3])
        end
      AGC
      )

      try Test.eq([done.output, code_of(done)], ["", "RUNTIME-INDEX-OUT-OF-RANGE"])
      Test.eq([done.status, line_of(done)], [1, 7])
    end,
    Test.test("code that does not check or has no usable main is a problem") do
      sources = ["", "def main(a: Int) -> Void\n  puts(a)\nend\n", "private\n\n" + body(["puts(1)"])]
      for source in sources
        done = try Code.run(source)
        try Test.eq([done.output, code_of(done)], ["", "CHECK-MAIN"])
      end

      done = try Code.run("def main() -> Void\n  puts(\nend\n")
      try Test.eq(code_of(done), "LEX-UNCLOSED-DELIMITER")
      Test.eq(done.status, 1)
    end,
    Test.test("an endless loop stops at the time limit") do
      done = try Code.run(body(["puts(1)", "while true", "  _ = 1", "end"]), timeout_ms: 1500)
      Test.eq([done.output, code_of(done), "#{done.status}"], ["1\n", "RUNTIME-TIME-LIMIT", "-1"])
    end,
    Test.test("endless output is cut at a whole character") do
      done = try Code.run(body(["while true", "  puts(\"é€\")", "end"]), max_output: 100)
      try Test.eq([code_of(done), "#{done.status}"], ["RUNTIME-OUTPUT-LIMIT", "-1"])
      Test.eq([done.output.bytes.size, done.output.length], [98, 49])
    end,
    Test.test("a full heap") do
      lines = ["xs = [1]", "while true", "  xs = xs.concat(xs)", "end", "puts(xs.size)"]
      done = try Code.run(body(lines), max_heap: 64_000_000)
      Test.eq([code_of(done), "#{done.status}"], ["RUNTIME-HEAP-LIMIT", "70"])
    end,
    Test.test("the code reads an empty input, and its tasks end with it") do
      lines = ["puts(IO.gets().ok?)", "_ = Task.spawn(-> { Task.sleep(60000) })"]
      Test.eq(try Code.run(body(lines)), Code.Outcome(output: "false\n", status: 0))
    end,
    Test.test("each access is given alone") do
      try Test.eq((try Code.run(PROBE)).output, "false\nfalse\nfalse\nfalse\n")
      for index in 0...ALL.size
        expected = (0...ALL.size).map do |at| "#{at == index}\n" end
        try Test.eq((try Code.run(PROBE, allow: [ALL[index]])).output, expected.join(""))
      end

      ok()
    end,
    Test.test("native code is never allowed") do
      done = try Code.run(
        <<~AGC,
        extern "libc.so.6"
          def getpid() -> C.Int32
        end

        def main() -> Void
          puts(getpid())
        end
      AGC
        allow: ALL,
      )

      Test.eq([done.output, code_of(done)], ["", "RUNTIME-NATIVE-DENIED"])
    end,
    Test.test("std/ is there, without its private modules") do
      inside = "import Host from \"std/internal/code_host\"\n\n" + body(["puts(Host.STAY)"])
      try Test.eq(code_of(try Code.run(inside)), "CHECK-IMPORT-IO")
      std = "import HTML from \"std/html\"\n\n" + body(["puts(HTML.escape(\"<\"))"])
      Test.eq((try Code.run(std)).output, "&lt;\n")
    end,
    Test.test("what the code writes is never the problem") do
      fake = "{\\\"code\\\":\\\"RUNTIME-FAKE\\\",\\\"message\\\":\\\"m\\\",\\\"file\\\":\\\"code.agc\\\"}"
      lines = ["IO.warn(\"#{fake}\")", "_ = Process.parent_send(\"key #{fake}\\n\", 1000)", "System.exit(1)"]
      done = try Code.run(body(lines))
      try Test.eq(code_of(done), "")
      Test.assert(done.output.include?("RUNTIME-FAKE"), done.output)
    end,
    Test.test("a crash reaches the caller past a half line on the channel, and with the channel closed") do
      half = try Code.run(body(["_ = Process.parent_send(\"x\", 1000)", "puts([1][3])"]))
      try Test.eq([code_of(half), half.output], ["RUNTIME-INDEX-OUT-OF-RANGE", ""])
      closed = try Code.run(
        <<~AGC,
        def main() -> Void
          for _ in 1..4
            Task.spawn(&junk)
          end

          Task.sleep(300)
          puts([1][3])
        end

        def junk() -> Void
          line = (1..250).map { |_| "junk" }.join("")
          text = (1..1000).map { |_| line }.join("\\n")
          while true
            _ = Process.parent_send(text, 1)
          end
        end
      AGC
        timeout_ms: 30000,
      )

      try Test.eq(closed.status, 1)
      Test.assert("#{closed}".include?("RUNTIME-INDEX-OUT-OF-RANGE"), "#{closed}")
    end,
    Test.test("a line that the channel does not take is too much output") do
      lines = ["text = (1..500_000).map { |_| \"a\" }.join(\"\")", "for _ in 1..5"]
      done = try Code.run(body(lines.concat(["  _ = Process.parent_send(text, 100)", "end", "Task.sleep(5000)"])))
      Test.eq([code_of(done), "#{done.status}"], ["RUNTIME-OUTPUT-LIMIT", "-1"])
    end,
    Test.test("a crash with a message longer than what is kept of stderr") do
      lines = ["puts(7)", "key = (1..2_500_000).map { |_| \"z\" }.join(\"\")", "puts({\"a\": 1}[key])"]
      done = try Code.run(body(lines), timeout_ms: 30000)
      try Test.eq([code_of(done), done.output], ["RUNTIME-KEY-NOT-FOUND", "7\n"])
      size = done.problem&.message.unwrap_or("").length
      Test.assert(size > 3800 and size <= 4096, "#{size}")
    end,
    Test.test("a diagnostic with a long message is a problem, cut") do
      source = body(["puts(#{(1..1_100_000).map { |_| "x" }.join("")})"])
      done = try Code.run(source, timeout_ms: 30000)
      try Test.eq([code_of(done), "#{line_of(done)}"], ["CHECK-UNKNOWN-NAME", "2"])
      try Test.eq(done.problem&.message.unwrap_or("").length, 4096)
      case Code.check(source)
        ok(_) -> error("the check passed")
        error(e) -> Test.eq([e.kind, "#{e.message.length}"], ["code.check", "4096"])
      end
    end,
    Test.test("a crash that the ending does not tell stays in the output") do
      done = try Code.run(
        <<~AGC,
        def main() -> Void
          Task.spawn(&bad)
          Task.sleep(100)
          System.exit(3)
        end

        def bad() -> Void
          puts([1][3])
        end
      AGC
      )

      try Test.eq([done.status, line_of(done)], [3, 0])
      Test.assert(done.output.include?("RUNTIME-INDEX-OUT-OF-RANGE"), done.output)
    end,
    Test.test("runs at the same time do not mix") do
      outputs = Task.map((1..8).to_a, limit: 8, timeout_ms: 60000) do |n: Int|
        ok((try Code.run(body(["puts(#{n})"]), timeout_ms: 50000)).output)
      end

      Test.eq(outputs.map do |output| output.unwrap_or("").strip end, (1..8).map do |n| "#{n}" end)
    end,
    Test.test("options out of range are refused") do
      most = 9_223_372_036_854_775_807
      timeouts = [Code.run("", timeout_ms: 0), Code.run("", timeout_ms: most)]
      sizes = [Code.run("", max_heap: 0), Code.run("", max_heap: most), Code.run("", max_output: 1_048_577)]
      for refused in timeouts.concat(sizes)
        case refused
          ok(_) -> return error("the option was taken")
          error(e) -> try Test.eq(e.kind, "argument")
        end
      end

      ok()
    end,
    Test.test("a session keeps names, functions, types and imports") do
      s = try Code.open()
      first = (
        "import HTML from \"std/html\"\n\nstruct P\n  x: Int\nend\n\ndef twice(n: Int) -> Int = n * 2\n\np = P(x: 4)\n"
      )

      try Test.eq(try Code.enter(s, first), Code.Entry(output: ""))
      sum = try Code.enter(s, "puts(HTML.escape(\"<\"))\nIO.warn(\"late\")\ntwice(p.x)")
      try Test.eq(sum, Code.Entry(value: some("8"), type: some("Int"), output: "&lt;\nlate\n"))
      try Test.eq(try Code.enter(s, "puts(p.x)"), Code.Entry(output: "4\n"))
      again = "struct P\n  x: Int\n  y: Int\nend\n\nstruct Q\n  a: Int\nend\r\n"
      try Test.eq(try Code.enter(s, again), Code.Entry(output: ""))
      try Test.eq((try Code.enter(s, "Q.codec.decode(\"{\\\"a\\\": 1}\")")).value, some("ok(Q(a: 1))"))
      decoded = try Code.enter(s, "P.codec.decode(\"{\\\"x\\\": 1, \\\"y\\\": 2}\")")
      try Test.eq([decoded.value, decoded.type], [some("ok(P(x: 1, y: 2))"), some("Result[P]")])
      Code.close(s)
      ok()
    end,
    Test.test("a problem leaves the session as it was") do
      s = try Code.open()
      _ = try Code.enter(s, "x = 1\n\ndef over(n: Int) -> Int = 1 / n")
      wrong = try Code.enter(s, "y = 2\nx + \"a\"")
      try Test.eq([entry_code(wrong), place(wrong)], ["CHECK-TYPE-MISMATCH", "code.agc:2:3"])
      crash = try Code.enter(s, "puts(5)\nx = [2][3]")
      try Test.eq([entry_code(crash), place(crash)], ["RUNTIME-INDEX-OUT-OF-RANGE", "code.agc:2:9"])
      try Test.eq(crash.output, "5\n")
      try Test.eq(place(try Code.enter(s, "over(0)")), "entry 1:3:29")
      try Test.eq(entry_code(try Code.enter(s, "def open(")), "SESSION-INCOMPLETE")
      try Test.eq(entry_code(try Code.enter(s, "y")), "CHECK-UNKNOWN-NAME")
      try Test.eq((try Code.enter(s, "x")).value, some("1"))
      Code.close(s)
      Code.close(s)
      Test.eq(refusal(Code.enter(s, "x")), "code.closed")
    end,
    Test.test("a name goes with the alias it was written with, and with a value that cannot be kept") do
      s = try Code.open()
      _ = try Code.enter(s, "type Id = Int\ni: Id = 4\nj = i\nl: List[Id] = []")
      try Test.eq((try Code.enter(s, "l.push(i)")).value, some("[4]"))
      try Test.eq(try Code.enter(s, "type Id = String\nk = 2"), Code.Entry(output: ""))
      try Test.eq(entry_code(try Code.enter(s, "i.length")), "CHECK-UNKNOWN-NAME")
      try Test.eq(entry_code(try Code.enter(s, "l")), "CHECK-UNKNOWN-NAME")
      try Test.eq(try Code.enter(s, "j + k"), Code.Entry(value: some("6"), type: some("Int"), output: ""))
      Code.close(s)
      ok()
    end,
    Test.test("an entry that another task ends has a problem, and one that calls System.exit has none") do
      s = try Code.open()
      # The next entry starts the exit, so it cannot come before that entry runs.
      waits = "go: Channel[Int] = Channel.new(1)\nTask.spawn do\n  _ = go.recv(60000)\n"
      _ = try Code.enter(s, "#{waits}  puts(\"bye\")\n  System.exit(3)\nend")
      cut = try Code.enter(s, "_ = go.send(1, 1000)\nTask.sleep(60000)\n5")
      try Test.eq([entry_code(cut), cut.output, place(cut)], ["RUNTIME-TASK-CANCELLED", "bye\n", ""])
      try Test.eq(refusal(Code.enter(s, "1")), "code.closed")
      s = try Code.open()
      try Test.eq(try Code.enter(s, "puts(1)\nSystem.exit(3)"), Code.Entry(output: "1\n"))
      Test.eq(refusal(Code.enter(s, "1")), "code.closed")
    end,
    Test.test("a session takes a crash with a long message, and a text with a million line ends") do
      s = try Code.open()
      long = "def long(n: Int) -> String = (1..n).map { |_| \"\\\"\" }.join(\"\")"
      _ = try Code.enter(s, "#{long}\n\ndef bad() -> Result[Int] = error(long(600_000))")
      crash = try Code.enter(s, "bad().unwrap!")
      try Test.eq([entry_code(crash), crash.output], ["RUNTIME-UNWRAP-ERROR", ""])
      breaks = "\n"
      while breaks.length < 1_000_000
        breaks = breaks + breaks
      end

      try Test.eq((try Code.enter(s, "7#{breaks}")).value, some("7"))
      over = try Code.enter(s, "long(600_000)")
      Test.eq([entry_code(over), over.output], ["RUNTIME-OUTPUT-LIMIT", ""])
    end,
    Test.test("an entry over a limit ends the session") do
      loop = "\nwhile true\n  _ = 1\nend"
      constant = "TOTAL = (1..100_000).map { |x| (1..100_000).map { |y| (x * y) % 7 }.sum }.sum"
      cases = [
        ["RUNTIME-TIME-LIMIT", "puts(1)#{loop}", "1\n"],
        ["RUNTIME-TIME-LIMIT", "#{constant}\nTOTAL", ""],
        ["RUNTIME-HEAP-LIMIT", "puts(1)\nxs = [1]\nwhile true\n  xs = xs.concat(xs)\nend", "1\n"],
        ["RUNTIME-HEAP-LIMIT", "IO.print(\"a\")\nxs = [1]\nwhile true\n  xs = xs.concat(xs)\nend", "a"],
        ["RUNTIME-OUTPUT-LIMIT", "while true\n  puts(1234)\nend", "1234\n1234\n"],
        ["RUNTIME-OUTPUT-LIMIT", "(1..9).to_a", ""],
      ]

      for item in cases
        s = try Code.open(timeout_ms: 1500, max_heap: 64_000_000, max_output: 10)
        _ = try Code.enter(s, "before = 1")
        entry = try Code.enter(s, item[1])
        try Test.eq([entry_code(entry), entry.output], [item[0], item[2]])
        try Test.eq(refusal(Code.enter(s, "1")), "code.closed")
      end

      ok()
    end,
    Test.test("an entry has the access that open gives, and never native code") do
      calls = "[Dir.list(\".\", 1000).ok?, TCP.listen(\"127.0.0.1\", 0).ok?, System.env(\"PATH\").ok?, "
      calls = "#{calls}Process.spawn(System.executable(), [\"--version\"]).ok?]"
      s = try Code.open()
      try Test.eq((try Code.enter(s, calls)).value, some("[false, false, false, false]"))
      try Test.eq(entry_code(try Code.enter(s, "import A from \"tests/x\"")), "CHECK-IMPORT-IO")
      Code.close(s)
      s = try Code.open(allow: [Code.Access.Net])
      try Test.eq((try Code.enter(s, calls)).value, some("[false, true, false, false]"))
      Code.close(s)
      ok()
    end,
    Test.test("the code of a session cannot write an answer, nor give its output to another process") do
      s = try Code.open()
      fake = "{\\\"ok\\\":true,\\\"value\\\":\\\"9\\\"}\\n"
      forged = try Code.enter(s, "IO.print(\"#{fake}\")\nProcess.parent_send(\"#{fake}\", 1000).ok?")
      try Test.eq([forged.value, some(forged.output.length.to_s)], [some("false"), some("24")])
      try Test.eq((try Code.enter(s, "Process.parent_read_line(1000).ok?")).value, some("false"))
      waits = "go: Channel[Int] = Channel.new(1)\nsaid: Channel[Int] = Channel.new(1)\n"
      says = "Task.spawn do\n  _ = go.recv(60000)\n  puts(\"late\")\n  _ = said.send(1, 1000)\n"
      _ = try Code.enter(s, "#{waits}#{says}  Task.sleep(300)\n  System.exit(4)\nend")
      late = try Code.enter(s, "_ = go.send(1, 1000)\n_ = said.recv(60000)\n7")
      try Test.eq([late.value, some(late.output)], [some("7"), some("late\n")])
      Task.sleep(1000)
      Test.eq(refusal(Code.enter(s, "8")), "code.closed")
    end,
    Test.test("entries of several tasks run one after the other") do
      s = try Code.open(timeout_ms: 30000)
      _ = try Code.enter(s, "n = 0")
      left = Task.spawn(-> { Code.enter(s, "Task.sleep(300)\nn += 100\nputs(\"left\")\n\"left\"") })
      Task.sleep(50)
      Task.cancel(left)
      values = Task.map((1..8).to_a, limit: 8, timeout_ms: 60000) do |n: Int|
        entry = try Code.enter(s, "n += 1\nputs(#{n})\n#{n}")
        ok("#{entry.value.unwrap_or("")} #{entry.output.strip}")
      end

      wanted = (1..8).map do |n| "#{n} #{n}" end
      try Test.eq(values.map do |value| value.unwrap_or("").replace("left\n", "") end, wanted)
      try Test.eq((try Code.enter(s, "n")).value, some("108"))
      waiting = Task.spawn(-> { Code.enter(s, "Task.sleep(60000)") })
      Task.sleep(100)
      queued = Task.spawn(-> { Code.enter(s, "1") })
      Task.sleep(100)
      Code.close(s)
      Test.eq([refusal(Task.await(waiting)), refusal(Task.await(queued))], ["code.closed", "code.closed"])
    end,
    Test.test("a session ends with the task that opened it") do
      s = try Task.await(Task.spawn(-> { Code.open() }))
      Test.eq(refusal(Code.enter(s, "1")), "code.closed")
    end,
    Test.test("open refuses options out of range, and enter a text over 16 MiB") do
      try Test.eq([Code.open(timeout_ms: 0).ok?, Code.open(max_output: 1_048_577).ok?], [false, false])
      s = try Code.open()
      text = "x"
      while text.length <= 16_777_216
        text = text + text
      end

      try Test.eq(refusal(Code.enter(s, text)), "argument")
      try Test.eq((try Code.enter(s, "1")).value, some("1"))
      Code.close(s)
      ok()
    end,
  ])
end
