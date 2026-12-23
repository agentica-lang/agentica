---
title: Code (std)
weight: 3
description: The std/code module, which checks and runs Agentica code that a program holds as text, with limits.
---

`std/code` is written in Agentica: `import Code from "std/code"`. It checks and runs code that arrives as text, such as what a language model writes for a tool that runs code.

The code runs in a process of its own, a second `agentica` of the same binary, and only text comes back. It starts with no access to files, the network, other programs or the environment, and with limits of time, output and Agentica heap.

**This is not a container.** The runtime refuses the calls that `allow` leaves out and applies the limits, but the operating system does not isolate the process, and some memory is under no limit (see `max_heap` below). Run hostile code inside a container or a cgroup with a memory limit as well.

## Code.check

```signature
Code.check(source: String) -> Result[Void]
```

Checks `source` as `agentica check` does, and runs nothing. Code without a `main` passes. It reads no file, so only `std/` imports work, and `source` has at most 16777216 bytes. A check that takes more than 10 seconds is an error of kind `code.failed`. A problem is an error of kind `code.check`: its message is the diagnostic with its help, and its `details` hold `code`, `file` (`code.agc`), `line` and `column`.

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

- `timeout_ms` covers the compile and the run, and is at most 1000000000.
- `max_heap` is the largest Agentica heap of the program, in bytes (at most 1099511627776), as [`--max-heap`](/cli/#options) counts it. Native buffers are outside it (above all those of `OpenSSL.KDF.scrypt`, which can take gigabytes), and so is the compile, which it does not stop but whose heap counts once the program runs. Only a limit of the system bounds them. Below about 32 MiB, `max_heap` only stops the heap from growing.
- `source` has at most 16777216 bytes, and `max_output`, the most bytes of output, is at most 1048576. The rest is dropped while the code runs, so the memory of the caller stays bounded.
- `allow` lists what the code may use; see [Access](#access).

The answer is a `Code.Outcome`:

| Field | Holds |
|---|---|
| `output: String` | what the code wrote to standard output, then what it wrote to standard error |
| `status: Int` | the exit status: the one of `System.exit`, 0 at the end of `main`, 1 after a failure, and -1 when a limit of time or output stopped the code or the status is not known |
| `problem: Optional[Code.Problem]` | why it failed: `code`, `message` and `position: Optional[Code.Position]` (`file`, `line`, `column`) |

A failure of the code is a `problem`, never an `error`, and the output holds what it had printed. An `error` means that the code could not be started: a bad option (`argument`), a program that runs under `--deny-run` (`denied.run`) or a failed start (`code.failed` or a kind of [Process.spawn](/library/io-and-system/process/#processspawn)). A `System.exit(3)` of the code is a status and no problem.

- The problem of code that does not check has the code of its diagnostic, such as `CHECK-TYPE-MISMATCH`, and an empty output. The problem of a crash has its `RUNTIME-` code, also for a crash of a task that no other task saw. A message has at most 4096 characters. A crash that `problem` does not report, such as a task's crash before a time limit or a `System.exit`, is a line of JSON in the output.
- `RUNTIME-TIME-LIMIT`, `RUNTIME-OUTPUT-LIMIT` and `RUNTIME-HEAP-LIMIT` have no position. With a full heap, output still in a buffer is lost. Code can imitate a full heap, with the exit status 70 and the line that the runtime writes.
- `RUNTIME-KILLED`, with no position, means that the system stopped the code with a signal: the status is 137 (SIGKILL, often for its memory), 139 (SIGSEGV) or 134 (SIGABRT). A `System.exit(137)` of the code looks the same.
- Standard input is empty. When `main` returns, the tasks it left running end.
- The code stops when the task that called `Code.run` is cancelled or the program ends, and no file is made for it. After a kill of the program (`SIGKILL`), a compile, or code that closed its channel to the parent, ends at most the time limit plus 2 seconds after it started. Code that is still computing a constant then has no time limit: it goes on until the constant is done.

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

## Code.open, Code.enter and Code.close

```signature
Code.open(timeout_ms: Int = 10000, max_heap: Int = 268435456, max_output: Int = 1048576, allow: List[Code.Access] = []) -> Result[Code.Session]
Code.enter(session: Code.Session, text: String) -> Result[Code.Entry]
Code.close(session: Code.Session) -> Void
```

A session is a process that keeps the names, functions, types and imports of what was entered in it. `open` takes the options of `Code.run`: `timeout_ms` and `max_output` are for each entry, the compile included, and `max_heap` is for the whole session. The compile is outside that heap. Every entry adds to it, also one that keeps no name: with the default, a session of small entries ends with `RUNTIME-HEAP-LIMIT` after 1,000 to 2,000 of them, so open a new one now and then, or raise `max_heap`.

`text` is one entry of at most 16777216 bytes: declarations, statements, or both, with no `main`. The answer is a `Code.Entry`:

| Field | Holds |
|---|---|
| `value: Optional[String]` | what the last expression gives, as `IO.inspect` shows it; `none` when the entry ends in a declaration, a statement or a `Void` call, and when it failed |
| `type: Optional[String]` | the type of that value |
| `output: String` | what the session wrote to standard output and standard error since the entry before |
| `problem: Optional[Code.Problem]` | why the entry failed, with the codes of `Code.run` |

- A problem of the check changes nothing. A crash keeps the effects that came before it, but none of the names and declarations of its entry. The session goes on after both.
- An entry over a limit of time, heap or output has the problem that `Code.run` gives and ends the session, and so does one whose process the system stopped. A value of more than `max_output` bytes is over the limit too, and so is one that takes more than 1 MiB as JSON, where a quote or a backslash counts up to four times; it is cut or `none`.
- A `System.exit` in the entry itself ends the session with no `problem`. When another task calls it, one that the entry started included, the entry that was running has the problem `RUNTIME-TASK-CANCELLED`, whose message has the status.
- In a closed or ended session `enter` is an error of kind `code.closed`, whose message says why it ended; an entry that was running when `close` came gets it too. A text that is too large is an `argument` error, and the session goes on.
- In a position, `file` is `code.agc` for the entry itself, whose first line is 1, and `entry 3` for the text of the third entry that the session took. A text that ends inside a declaration or an expression is `SESSION-INCOMPLETE`.
- A name keeps its type, unless a new one is written: `x: String = "s"` after `x = 1`. Names that start with `agc_entry_`, `agc_shown_` or `AgcEntry` are `SESSION-RESERVED-NAME`.
- A type or function declared again replaces the old one, and a name that holds a value of the old type is dropped. So is a name written with a type alias (`n: Id = 4`) when the alias stands for another type later. A struct cannot become an enum (`SESSION-KIND-CHANGE`).
- A name whose type the session cannot write is not kept, and neither is the value it had before: a type of a file that the session does not import, or one private to an imported file. The name is kept when it is written with an alias that an imported file exports (`x: Models.User = ...`).
- A value whose type names `Codec` (`Codec[User]`, `List[Codec[User]]`) has no `inspect` and is shown by its type.
- Entries of several tasks run one after the other, and `timeout_ms` counts from the start of each. When a task is cancelled in `enter`, its entry goes on to its end or its limit, and the next one waits for it.
- A task that an entry starts runs on after it. What it prints is in the output of the entry that runs then, or of the next one, and counts in its `max_output`. Its crash is a line of JSON there, whose lines count from the start of the session.
- Standard input is empty, and [Process.parent_send](/library/io-and-system/process/#processparent_read_line-and-processparent_send) finds no channel.
- `close` ends the session and an entry that runs in it. Closing twice is fine. A session also ends with the task that opened it, however that ends, and when the program is killed.

```agentica
import Code from "std/code"

def show(entry: Code.Entry) -> Void
  case entry.problem
    some(problem) -> puts("#{entry.output}#{problem.code}: #{problem.message}")
    none -> puts("#{entry.output}#{entry.value.unwrap_or("-")} : #{entry.type.unwrap_or("-")}")
  end
end

def main() -> Void
  session = Code.open(timeout_ms: 5000).unwrap!
  for text in ["prices = [3, 4]", "prices.sum", "prices[5]", "puts(prices.size)\nprices.first"]
    show(Code.enter(session, text).unwrap!)
  end

  Code.close(session)
end
```

```output
- : -
7 : Int
RUNTIME-INDEX-OUT-OF-RANGE: index 5 is outside a list of length 2
2
3 : Int
```

## Access

| `Code.Access` | Allows |
|---|---|
| `Files` | `File`, `Dir` and `Path`, and imports of files, from the working folder of the caller |
| `Net` | `TCP`, `UDP`, `TLS`, `DNS` and `std/http` |
| `Run` | `Process`: the programs that the code starts have none of these limits, and one that it leaves behind can go on after it. If that one holds the output streams, the standard error is lost, the status after a `System.exit` or a full heap is -1 with no `problem`, and output over the limit is lost whole |
| `Env` | `System.env`: the environment of the caller |

- A call that is not allowed returns an `error` of the family `denied` to the code (see [Builtin kinds](/library/errors/error/#builtin-kinds)).
- Imports of `std/` work with no access. Native code is always refused, whatever `allow` lists (`RUNTIME-NATIVE-DENIED`).
- With `Files` or `Run` and without `Env`, the code's process gets only `PATH` from the environment, so `pkg/` imports from the library folder of the user are not found (that needs `HOME`). On Windows it gets the whole environment, which a program that it starts can read.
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
