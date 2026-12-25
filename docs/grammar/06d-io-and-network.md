### TCP, UDP, TLS and HTTP

Networking uses the normal expression syntax and lightweight tasks. The network
names in §4 are reserved, and handles are opaque: they belong to their run and
close when it ends. No CLI flag is needed; `--deny-net` turns them off
([`06b-builtins.md`](06b-builtins.md)). The functions, the timeouts, the limits
and the errors are in the
[`TCP, UDP, TLS and HTTP` page](../../site/content/library/io-and-system/network.md);
the protocol is in [`docs/vm/10-io-http.md`](https://github.com/agentica-lang/agentica/blob/master/docs/vm/10-io-http.md) and
[`docs/vm/10-io-tls.md`](https://github.com/agentica-lang/agentica/blob/master/docs/vm/10-io-tls.md).

#### HTTP client and server (`std/http`)

HTTP is the `std/http` library, imported with `import HTTP from "std/http"`; any
alias works. It calls the internal module `HttpWire`, which no other module can
name (`CHECK-UNKNOWN-NAME`). Its builtin records and handles are re-exported
as `HTTP.Request`, `HTTP.Response`, `HTTP.Header`, `HTTP.ClientOptions`,
`HTTP.ServerOptions` and `HTTP.Server` (§5b, "Re-exports") and
reserve no name. A complete program is in
[`examples/http_server.agc`](../../examples/http_server.agc).

### Logging (`std/logger`)

`std/logger` is imported with `import Logger from "std/logger"`. It calls the
internal module `LogRegistry`, which no other module can name
(`CHECK-UNKNOWN-NAME`). Its builtin types `LogRegistry.Level` and
`LogRegistry.Event` are re-exported as `Logger.Level` and `Logger.Event`
(§5b, "Re-exports") and reserve no name. The levels, handlers and formats are
in the
[`Logger` page](../../site/content/library/io-and-system/logger.md).

### Files and paths

`File`, `Dir` and `Path` are reserved; `File.Handle` and `File.Info` are members
of `File`. A file handle is opaque, belongs to one evaluation, and closes when
it ends. The host user's permissions apply; `--deny-fs` turns these calls off.
Every File, Dir and Path call that takes `timeout_ms` defaults it to 30000, and
`File.open` defaults `mode` to `"read"` (see "Default parameter values" in
section 6). The calls, the platform differences and the errors are in the
[`File, Dir and Path` page](../../site/content/library/io-and-system/files.md);
the compression calls are in the [`Zlib`
page](../../site/content/library/text-and-data/zlib.md) (`Zlib` is a reserved
name).

### Processes

`Process` is an opaque handle, with no constructor, fields, equality or JSON
encoding; `IO.inspect` prints `<Process>`. `agentica --deny-run file.agc` (or
`--sandbox`) turns the starts off. The calls, the lookup of a command, the
captured output and the channel to a child are in the
[`Process` page](../../site/content/library/io-and-system/process.md).

### Native code

An `extern` block (section 5) declares C functions of a native library, which a
program then calls like any `def`. The calls that read and write memory, the
resources, the out parameters, the structs, the compute calls and the waits are
in the
[`Native code` pages](../../site/content/library/io-and-system/native/_index.md).

```ruby
extern "libm.so.6"
  def cos(x: C.Double) -> C.Double
end
```

The rules (the C types and the codes of a bad one, the library string and
`Native.load`, `Native.function?`, resources, callbacks, `--deny-native`, the
systems that run native code) are in those pages. The language fixes these:

- `C.UInt64` and `C.ULong` do not exist (`PARSE-EXTERN-TYPE`): declare a
  `uint64_t` or `size_t` as `C.Int64` and an `unsigned long` as `C.Long`.
- `C.Pointer` is a builtin type that any code may hold, with no `==`. A
  resource has no `to_s` (`CHECK-TYPE-MISMATCH`) and no JSON encoding
  (`CHECK-NOT-ENCODABLE`), as other handles.
- `Native.closed?(x)` and `Native.size_of(Name)` take a resource or buffer and a
  struct name; any other argument is `CHECK-TYPE-MISMATCH`.
- `Native.callback(Name, &function)` takes a declared function named with `&`:
  an `Fn` value or a function of an extern block is `CHECK-NATIVE-CALLBACK`.
- The VM trusts the signature: a wrong one is undefined behavior in C, and
  native code runs with the rights of the program.
- A function of an `extern module` block (section 5) crosses only the
  types that its
  [page](../../site/content/library/io-and-system/native/modules.md) lists; any
  other is `CHECK-NATIVE-TYPE`. The first call loads the module and binds the
  function by name, and a table that does not match its signature is
  `RUNTIME-NATIVE-SIGNATURE` (`RUNTIME-NATIVE-LOAD` if the module does not
  load).
- A `main def` of that block runs on the first thread of the process, one call
  at a time in the order the tasks made them, while the task waits as for a
  `compute def`. A program that declares one, called or not, runs its tasks on
  other threads.
- `Native.waker()` gives a `Native.Waker`, which such a block takes as a whole
  parameter type only (elsewhere it is `CHECK-NATIVE-TYPE`).
  `waker.wait(timeout_ms)` waits until C wakes it and gives a `Result[Void]`.
