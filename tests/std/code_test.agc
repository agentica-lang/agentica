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
      Test.eq(done, Code.Outcome(output: "1\n", status: 3))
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
          text = (1..200000).map { |_| "junk\\n" }.join("")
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
  ])
end
