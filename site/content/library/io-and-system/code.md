---
title: Code (std)
weight: 3
description: The std/code module, which checks and runs Agentica code that a program holds as text, with limits.
---

`std/code` is written in Agentica: `import Code from "std/code"`. It checks and runs code that arrives as text, such as what a language model writes for a tool that runs code.

The code runs in a process of its own, a second `agentica` of the same binary, and only text comes back. It starts with no access to files, the network, other programs or the environment, and with limits of time, memory and output.

**This is not a container.** The runtime refuses the calls that `allow` leaves out and applies the limits, but the operating system does not isolate the process. Run code from strangers inside a container as well.

## Code.check

```signature
Code.check(source: String) -> Result[Void]
```

Checks `source` as `agentica check` does, and runs nothing. Code without a `main` passes. A problem is an error of kind `code.check`: its message is the diagnostic with its help, and its `details` hold `code`, `file` (`code.agc`), `line` and `column`.

```agentica
import Code from "std/code"

def main() -> Void
  source = <<~AGC
    def main() -> Void
      puts(1 + "a")
    end
  AGC

  case Code.check(source)
    ok(_) -> puts("fine")
    error(e) -> puts("#{e.details["code"]} at line #{e.details["line"]}")
  end
end
```

```output
CHECK-TYPE-MISMATCH at line 2
```

## Code.run

```signature
Code.run(source: String, timeout_ms: Int = 10000, max_heap: Int = 268435456, max_output: Int = 1048576, allow: List[Code.Access] = []) -> Result[Code.Outcome]
```

Runs `source`, a program with a public `main`, and waits for its end.

- `timeout_ms` covers the compile and the run.
- `max_heap` is the most memory the program may use, in bytes, as [`--max-heap`](/cli/#options) counts it. It does not limit the compile.
- `max_output` is the most bytes of output, at most 1048576. The rest is dropped while the code runs, so the memory of the caller stays bounded.
- `allow` lists what the code may use; see [Access](#access).

The answer is a `Code.Outcome`:

| Field | Holds |
|---|---|
| `output: String` | what the code wrote to standard output, then what it wrote to standard error |
| `status: Int` | the exit status: the one of `System.exit`, 0 at the end of `main`, 1 after a failure, and -1 when a limit of time or output stopped the code |
| `problem: Optional[Code.Problem]` | why it failed: `code`, `message` and `position: Optional[Code.Position]` (`file`, `line`, `column`) |

A failure of the code is a `problem`, never an `error`, and the output holds what it had printed. An `error` means that the code could not be started: a bad option (`argument`), a program that runs under `--deny-run` (`denied.run`) or a failed start (`code.failed` or a kind of [Process.spawn](/library/io-and-system/process/#processspawn)). A `System.exit(3)` of the code is a status and no problem.

- The problem of code that does not check has the code of its diagnostic, such as `CHECK-TYPE-MISMATCH`, and an empty output. The problem of a crash has its `RUNTIME-` code, also for a crash of a task that no other task saw.
- `RUNTIME-TIME-LIMIT`, `RUNTIME-OUTPUT-LIMIT` and `RUNTIME-HEAP-LIMIT` have no position. With a full heap, output still in a buffer is lost.
- Standard input is empty. When `main` returns, the tasks it left running end.
- The code stops when the task that called `Code.run` is cancelled or the program ends, and no file is made for it.

```agentica
import Code from "std/code"

def main() -> Void
  source = <<~AGC
    def main() -> Void
      puts("start")
      puts([1, 2][5])
    end
  AGC

  done = Code.run(source).unwrap!
  puts(done.output)
  case done.problem
    some(problem) -> puts("#{problem.code}: #{problem.message}")
    none -> puts("status #{done.status}")
  end
end
```

```output
start

RUNTIME-INDEX-OUT-OF-RANGE: index 5 is outside a list of length 2
```

## Access

| `Code.Access` | Allows |
|---|---|
| `Files` | `File`, `Dir` and `Path`, and imports of files, from the working folder of the caller |
| `Net` | `TCP`, `UDP`, `TLS`, `DNS` and `std/http` |
| `Run` | `Process`: the programs that the code starts have none of these limits, and one that it leaves behind can go on after it |
| `Env` | `System.env`: the environment of the caller |

- A call that is not allowed returns an `error` of the family `denied` to the code (see [Builtin kinds](/library/errors/error/#builtin-kinds)).
- Imports of `std/` work with no access. Native code is refused with any access (`RUNTIME-NATIVE-DENIED`).
- With `Files` or `Run` and without `Env`, the code's process gets only `PATH` from the environment. On Windows it gets the whole environment, which a program that it starts can read.
- `Files` and `Run` reach what the user of the caller can reach, other processes too. Give them only to code you trust.

## A tool that runs code

A tool of an MCP server or an agent takes the code from its arguments and answers with text that the model can act on:

```agentica
import Code from "std/code"

struct Arguments
  source: String
end

def run_code(arguments: String) -> Result[String]
  given = try JSON.decode(arguments, Arguments)
  done = try Code.run(given.source, timeout_ms: 5000, max_output: 20_000)
  case done.problem
    none -> ok(done.output)
    some(problem) ->
      line = problem.position&.line.unwrap_or(0)
      ok("#{done.output}#{problem.code} at line #{line}: #{problem.message}")
  end
end

def main() -> Void
  good = {"source": "def main() -> Void\n  puts((1..10).sum)\nend\n"}
  bad = {"source": "def main() -> Void\n  puts(10 / 0)\nend\n"}
  for call in [good, bad]
    puts(run_code(JSON.encode(call)).unwrap!)
  end
end
```

```output
55

RUNTIME-DIVISION-BY-ZERO at line 2: division by zero
```
