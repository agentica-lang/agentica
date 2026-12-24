# Unit tests (`Test`)

`Test` is a builtin module (no import). `Test` is reserved; `Test.Case` is its
member.

```text
Test.test(name: String, body: Fn[Result[Void]]) -> Test.Case
Test.run(tests: List[Test.Case]) -> Void
Test.eq(actual: T, expected: T) -> Result[Void]
Test.ok?(result: Result[T]) -> Result[Void]
Test.error?(result: Result[T]) -> Result[Void]
Test.assert(condition: Bool, message: String) -> Result[Void]
Test.skip(reason: String) -> Result[Void]   # return or try it: SKIP, counted as skipped
```

A test file is a program whose `main` calls `Test.run` with a list of
`Test.test(name) do ... end` blocks, each returning `Result[Void]`. Assertions
return `Result[Void]` too: chain them with `try` and let the last one be the
block's result (there are no exceptions, so `try` is the only way to stop a test
early).

```ruby
def parse_port(text: String) -> Result[Int]
  n = try text.strip.to_i
  return error("port out of range: #{n}") if n < 1 or n > 65535

  ok(n)
end

def main() -> Void
  Test.run([
    Test.test("parses a port") do
      try Test.eq(parse_port("8080"), ok(8080))
      Test.eq(parse_port(" 80 "), ok(80))
    end,
    Test.test("rejects zero") do
      Test.error?(parse_port("0"))
    end,
    Test.test("default is privileged") do
      Test.assert(parse_port("80").unwrap! < 1024, "default port must be privileged")
    end
  ])
end
```

A `*_test.agc` file may instead have no `main`: its top-level `test_*`
functions are its tests, in source order, each named after the function
without `test_`, `_` as spaces (`test_parses_port` is `parses port`). Each
takes no parameters and returns `Result[Void]`, written so (not a type alias);
a function body needs its `return`.

```ruby
def test_parses_port() -> Result[Void]
  try Test.eq(parse_port("8080"), ok(8080))
  Test.eq(parse_port(" 80 "), ok(80))
end
```

`CHECK-TEST-MAIN`: a test file with both `main` and `test_*` functions (a
helper named `test_*` too: rename it). Without `main`: `CHECK-TEST-SIGNATURE`
for a test function with parameters, type parameters or another result;
`CHECK-TEST-NAME` for one named just `test_`. `agentica check` checks these for
`*_test.agc` files; running a test file with no `main` is `CHECK-MAIN`.

- `Test.eq(actual, expected)`: actual first (the expected type comes from the
  left argument, so `Test.eq(error("x"), r)` is `CHECK-RESULT-TYPE`; write
  `Test.eq(r, error("x"))`). Both have one data type: numbers, `Bool`, `String`,
  `nil`, ranges, `JSON.Value`, and lists, maps, sets, Results, structs and enums
  of those; `Fn`, `Task`, handles, `Test.Case` and two different types are
  `CHECK-TYPE-MISMATCH`. Maps compare in any key order and sets in any element
  order; Floats by IEEE 754 (NaN is not equal to itself); a `JSON.Value` as `==`
  does (object keys in any order, numbers by value). A `Bytes` shows as quoted text, the first 32
  bytes with the escapes of a String (`<Bytes 7 "+OK\r\n\x00\xFF">`).
- `Test.ok?(r)` and `Test.error?(r)` check a Result's tag;
  `Test.assert(cond, message)` fails with `message`.
- `return Test.skip("why")` (or `try` it) ends the test as skipped: `SKIP`
  with the reason, counted under `skipped`, exit code 0. It never hides a
  failure: an assertion failing before or after it, another error result, a
  crash or leftover tasks still fail the test. A BDD step skips with the
  `skip` of `std/bdd` (`bdd.md`).
- A failed assertion counts against its test even when its Result is
  discarded (`_ = Test.eq(a, b)`), including one made in a task the test
  spawned. A bare assertion followed by another statement is
  `CHECK-UNUSED-RESULT`: `try` it, or leave it as the last statement of a test
  block. Outside a test an assertion only returns its Result.
- Names must be non-empty and different in a file (`RUNTIME-TEST-NAME` at the
  `Test.test` call). Call `Test.run` from `main` itself: in a test or a spawned
  task it is `RUNTIME-TEST-RUN`. `Test.run` never returns; run directly it
  prints `run this file with agentica test` and exits 2.
- Under `agentica test` the runner talks to the file on a channel of its own
  (descriptors 3 and 4), so the file's stdin and stdout are its own. The runner
  closes stdin at once (`IO.gets` is an end-of-input error). Print anything with
  `puts`/`print`/`IO.inspect`: it is shown only under a failed test.
- A task crash outside every test (say, in a task `main` started) that nothing
  awaited fails the whole file (exit 1 with the crash summary).
- Each test runs in its own task and fails with, in this order: a crash (its own
  code and span), its first failed assertion (`RUNTIME-TEST-ASSERTION` at the
  assertion), an `error(m)` returned by the block (`RUNTIME-TEST-ERROR`), tasks
  it left running (`RUNTIME-TEST-PENDING-TASKS`; they are stopped), or a task it
  spawned that crashed unawaited (`RUNTIME-TASK-CRASHED`). Await every task you
  spawn in a test, also after `Task.cancel`, and call `wait` on a `std/http`
  server after `close_server`: both only ask for the end. The next test still
  runs after a crash.
- Each test's `Random` generator is seeded from the run's seed and the test's
  name, so values do not depend on the other tests.
- Test the functional core in process: feed request bytes to the function the
  server calls, pass the clock as an argument (no sleep), and compare laws to a
  `Map` model. One smoke test of the real binary covers the I/O loop.
- Test the code of the application or package you work on, at any level (unit,
  integration, end to end, BDD). Do not write a test whose only subject is an
  installed package you only consume (a dependency in `agentica.toml`): its own
  repository tests it. A test of your code may use packages along the way.
- Property tests (a law checked on many generated inputs, shrunk to the
  smallest failure, with a seed to replay) come from the `prop` package:
  `agentica add prop https://github.com/agentica-lang/packages --tag
  prop-X.Y.Z --subdir prop --group test` (the newest `prop-*` tag; docs:
  <https://www.agentica-lang.com/packages/prop/>). Use one for parsers of
  untrusted bytes, round trips (encode and decode), and lengths or option
  values at their limits.
- To fake a file, the clock or a call, pass a struct of `Fn` fields (an
  effects record: real one at startup, another in the test); see Effects in
  `site/content/style.md`.

## Running tests

- Name the file `*_test.agc` and run `agentica test` (searches `test/` and
  `specs/`), `agentica test test/ports_test.agc`, or `agentica test --only TEXT`
  (tests and scenarios whose name contains `TEXT`). Test files and `.feature`
  files share one report and the BDD exit codes (`bdd.md`).
- Lines: `PASS file / name`, `FAIL file / name` then `file:line:col [CODE]
  message`, for a crash the call stack, and the test's own stdout indented by
  two spaces; `NOT RUN file / name` for a test not run. A file that fails
  before or after its tests (exit, crash in `main`, no `Test.run`:
  `RUNTIME-TEST-RUN`) is a file error with what it printed and its stderr.
- Each test file runs in its own child VM, each test in its own task, 30 seconds
  per test (`RUNTIME-TEST-TIMEOUT`; `agentica test --test-timeout-ms N` sets
  it, 1 to 86,400,000); `main` has 30 seconds to reach `Test.run`
  (a file error with the same code). `System.exit`, a step limit or a timeout in
  a test ends the file's run: the rest is not executed. A front-end error in a
  test file is a file error; the other files still run.
- Files run at once, at most 4 by default: give each port 0 and a folder of its
  own, or run `agentica test --jobs 1`.
- A file runs with `--max-steps` 1,000,000 x (the tests it runs + 1), shared by
  its tests (`RUNTIME-STEP-LIMIT` ends the file), so `--only` lowers it:
  measure a heavy test with `System.Profile.steps`. `agentica test --max-steps
  N|unlimited` replaces the 1,000,000 (once; else `RUNTIME-BDD-USAGE`); a
  scenario gets N x (its steps + 1).
- A passed test's output is dropped; a failed one shows the last 64 Ki
  characters. Stdout is limited to 1 MiB per test and stderr to 1 MiB for the
  whole file: past a limit the running test (or the file) fails with
  `RUNTIME-BDD-OUTPUT-LIMIT`. The run always has a seed; `--seed N` replays it
  (the report shows the seed when the run fails).
