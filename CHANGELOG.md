# Changelog

All notable changes to this project will be documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.1.0/),
and this project adheres to [Semantic
Versioning](https://semver.org/spec/v2.0.0.html).

## [Unreleased]

### Added

- `agentica build --exe` puts the machine code of the `@Native(pure)` functions in the file, which runs it with no C compiler on any 64-bit processor of the same kind; `BUILD-AOT` now says why a file has only bytecode (#2482).
- `agentica lint --aot` lists the functions worth a `@Native(pure)` mark, and those with one single reason against it (#2486).

### Changed

- After an edit, a program with `@Native(pure)` functions compiles only what the edit changes, as a program without them, and seldom starts the C compiler when no marked function, nor one that it calls, changed (#2515).
- With a `CC` whose options need a library of the compiler (`--coverage`, `-fsanitize=...`, `-pg`), the `@Native(pure)` functions get no machine code: they run as bytecode, with the notice `AOT-UNBUILT`.
- `agentica check` is several times faster when many files import one with a broken declaration (84 s to 18 s in a project of 339 files) (#2519).
- `agentica lint` and `Analysis.lint` look inside `module` blocks too, and no longer suggest an import by name that does not check: of a type in a block of another file, or of a name that the file already has (#2501).

### Fixed

- Windows: `agentica.exe` and the programs of `build --exe` declare per-monitor DPI awareness, so Windows no longer stretches their windows and dialogs on a scaled screen; a program that draws its own windows and does not handle DPI now shows them small instead of blurry (#2496).

## [0.52.0] - 2026-12-31

### Added

- `Analysis.lint(session, path)` in `std/analysis` gives the suggestions of `agentica lint` for a file, with the text of an unsaved buffer (#2161).

### Changed

- **Breaking:** a last `if` with an `else`, as a last `case`, gives the value of its block everywhere and at any depth, so a `Task[Void]` whose branches all end with a value stops compiling, and branches of two types are `CHECK-TYPE-MISMATCH` unless one gives nothing. End a branch with `_ = compute()` to give nothing (#2457).
- **Breaking:** a block that needs a struct of a file that is not imported has to import that file and write the type of its parameter: `->(p: Pens.Pen) { ... }`. Until now it depended on the other files of the program.
- A `case` that ends a block gives nothing when one arm gives nothing, whatever the order and the types of the others (#2457).
- After an edit, `agentica FILE.agc`, `agentica compile` and `agentica test` compile only what the edit changes and take the rest from `_build/bytecode/`: a project of 140 files is ready in less than half the time. The first compile takes about a quarter longer; use `--no-cache` in a CI job that compiles once (#2409).
- Compiling a large program is about a fifth faster: the JIT now runs the compiler too. `--jit off` and `AGENTICA_JIT=off` turn it off there as well.
- `agentica check` of a project answers much sooner when a module that many files import has a syntax error, an unknown or unused name, or an error in a function body (#2407).
- A large table of constants of an enum with many cases is checked up to three times faster (#2409).

### Fixed

- The type of a block parameter that comes from a field it reads (`->(p) { p.width }`) no longer depends on structs of files that the file does not import, so an unrelated file no longer makes a program fail.
- `std/analysis`: a question that spells the path of a file in another way than `Analysis.update` did (`./app.agc` for `app.agc`) is answered from the buffer, not from the file on disk (#2500).
- On macOS, a program with a window (a `main def`) no longer loses a signal, such as Ctrl-C, that comes right after another one (#2506).

## [0.51.0] - 2026-12-29

### Added

- `Task.pass()` gives the turn to the other ready tasks (#2434).
- Experimental: `AGENTICA_JIT_GENERATOR=asmjit` makes the JIT write its code with AsmJit, on Linux x86-64 and arm64 (#2462).
- `agentica build --exe` works on macOS too. The file is signed ad hoc and not notarized, so macOS stops a downloaded one until the user allows it (#2436).
- `@Native(pure)` functions of numbers and Bools, which may read `List[Int]`, `List[Float]` and `Bytes` (also with `index` and `to_i`), are compiled to machine code with the system C compiler by `run`, `test` and `compile`; `--aot=off` turns it off (#2434).

### Changed

- With `--max-heap`, the memory of `Native.memory_pointer` and `Native.from_string` counts until it is freed: a buffer that does not fit fails with `RUNTIME-INVALID-COUNT` (#2432).
- `agentica build --exe` refuses an existing `agentica.toml` or `agentica.lock` as its output (`BUILD-OUTPUT`) instead of replacing it (#2436).
- Loops of `Float` operators run faster in compiled code: `+`, `-`, `*`, `/`, negation, `<`, `<=`, `>` and `>=` no longer call a function (#2462).

### Fixed

- On Windows, a `Path.remove` in progress no longer makes a `Path.rename` into the same folder fail, and a removed file that a program still has open frees its name at once on NTFS; `Path.remove` now fails on a file system that cannot give the path of an open file (#2463).

### Security

- On Windows, `Path.remove` could delete a file outside of its path when another process that may create symbolic links changed a folder of that path during the removal; every version since 0.5.0 is affected (#2463).

## [0.50.1] - 2026-12-28

### Fixed

- An `if` with an `else` that ends a block gives its value where the block must give one, as in `map` of a list (#2451).

## [0.50.0] - 2026-12-26

### Added

- `agentica build --exe FILE.agc [-o OUT]` writes one executable file that runs the program on a machine without Agentica, on Linux and Windows; `--no-source` leaves the text of the sources out of it (#2273).
- `Process.Output` has the exit `status` (`none` while the program still runs) and `closed`, whether its output and error had ended (#2399).

### Changed

- **Breaking:** when a program has ended but another one that it started holds its streams, `Process.output` gives at the timeout what came, with `closed: false`, not `process.timeout`. Check `closed` when you need all of the output (#2399).
- **Breaking:** `Process.output` waits for the end of the program too; for one that closed its streams and runs on, it gives what came at the timeout, with the status `none` (#2399).
- **Breaking:** the JSON of a `Process.Output` from an older version has no `closed`, so it no longer decodes (#2399).
- **Breaking:** `JSON.schema` and `codec.schema` name a type of another file or `module` block in `$defs` as it is declared (`Leaf`, `Box[Leaf]`), not `@2::Leaf`; a second type of that name is `Leaf-2` (#2393).
- `agentica test` compiles faster when groups of test files import the same modules: 35 % fewer VM steps for a package with 35 test files and `blank_line_after_end` on (#2409).
- `agentica check` after an edit is faster for programs with one-line functions (`def f() -> T = value`): 64 % fewer VM steps for a program of 55 files (#2409).

### Fixed

- `Process.wait` gives the exit status when the program has ended, also while another program that it started holds its standard error (#2399).
- `Code.run` with `Code.Access.Run` gives the exit status, the standard error and the first 1 MiB of output of code that leaves behind a program that holds its output (#2399).
- `agentica test` tells how a test that leaves such a program behind ended the file, not `RUNTIME-TEST-TIMEOUT` (#2399).
- With `--max-heap` (and `max_heap` of `std/code`), the memory of `OpenSSL.KDF.scrypt` and `pbkdf2_hmac_sha256` counts: a call that does not fit gives an error of kind `crypto.failed` (#2398).
- After the standard output or error of a program passed 1 MiB, `Process.channel_read_line` still finds the lines that the program sends later (#2404).
- After a kill (`SIGKILL`) of the program that called `Code.run`, the code ends soon after its time limit also while it computes a constant or is inside one long operation of the runtime (#2400).
- Small lists, maps, structs and closures that a program drops no longer keep the big strings in them: a program that made 2 GB of them peaks at about 43 MB, not 570 MB, and stays under `--max-heap` (#2433).
- `agentica help` accepts the method form that it prints and suggests (`codec.members`, `list.select`), and no longer suggests the name it was given (#2394).

## [0.50.0-beta.2] - 2026-12-25

### Added

- `main def` in an `extern module` block runs a function of a native module on the first thread of the process, as UI toolkits need (`AN_MAIN`, API 1.7 of native modules) (#1475).
- A native module can run a UI toolkit's loop inside a `main def` (`an_main_attach`, `an_main_drain`), and what a `main def` made is freed on the first thread (#1475).
- `Native.waker()` and `waker.wait(timeout_ms)`: the C code of a native module wakes a waiting task from any thread (`an_get_waker`, `an_waker_wake`) (#1475).

### Changed

- Reads of nested fields (`a.b.c`) run faster (#2418).

### Fixed

- On Windows a deadlock ends the run with `every task is waiting and nothing can wake them` instead of hanging (#1475).

## [0.50.0-beta.1] - 2026-12-24

### Changed

- In the bytecode of `a.b.c`, every `field` writes the register of the result, so a VM can see that `a.b` is not read again and skip its copy (#2417).

## [0.49.0] - 2026-12-23

### Removed

- **Breaking:** `agentica repl`. Write a file and run it; to run entries over a session from a program, use `Code.open` and `Code.enter` of `std/code` (#2392).

### Changed

- **Breaking:** `agentica test` runs up to 4 test files and scenarios at once, fewer on fewer cores. Use `--jobs 1`, one at a time as before, when they share a port, a folder or a database (#2408).
- After an edit inside the body of a function that is not generic, `agentica check` checks that file and not its importers: under 1 s, not 5 s, on a project of 140 files (#2402).
- **Breaking:** `std/queue` holds any type, has `from` and `to_a`, and `push` and `pop` cost about the same at any size. `QueueState` is now `Queue.Queue[T]`, `items` is private, and `Queue.new()` needs a type (#988).

### Added

- `codec.schema` gives the JSON Schema of the type of a `Codec[T]`, so generic code needs only the codec (#1166).
- `std/code` checks and runs Agentica code held as text, in a process of its own with limits and only the access you allow: `Code.check`, `Code.run`, and sessions with `Code.open` (#2395).

### Fixed

- `agentica test --jobs N`: a `before_all` that no worker gets past reports as with one job, as one failed scenario and the others not run (#2408).
- `agentica test`: a failed `before_all` whose worker ends early is no longer shown as `RUNTIME-BDD-PREMATURE-EXIT` (#2408).
- `agentica test`: scenarios that start at once compile their program one time, not once each (#2408).
- The function forms of `Codec.decode`, `encode`, `from` and `members` now refuse at check time a first argument that is no codec (`CHECK-TYPE-MISMATCH`) (#1166).
- macOS: `Process.close` and `Process.signal_group` no longer fail on a `pgroup: true` child that has just ended.

## [0.48.0] - 2026-12-22

### Added

- `--max-depth N` for a run, `agentica run`, `agentica test` and `agentica repl`: how deep calls nest in a task before `RUNTIME-STACK-OVERFLOW`, 1 to 1000000 (default 10000) (#2267).

### Changed

- A task deep in a recursion that allocates runs faster (almost 5 times at 900,000 calls); its peak memory can be higher (310 MB and not 175 MB there) (#2267).
- `agentica check` over a folder or several files checks the files of a project together, so a module that they share is checked once: less than half the CPU time on a project of 140 files, and about a fifth after an edit of a module that many import, also when the edit leaves a style problem there; it can use more memory (#2348).
- `agentica check` remembers the files that passed, and does not check them again while nothing they depend on changes: with nothing changed, a project of 140 files takes 0.3 s and not 20 s (#2348).

### Fixed

- `agentica test` applies `--max-heap`, before or after `test`, and refuses `--flush-timeout`, `--dump` and `--dump-ir` instead of ignoring them (#2381).

## [0.47.1] - 2026-12-22

### Changed

- `agentica test` compiles the test files of a folder together, so a module that they share is compiled once: a first run of 30 test files over 80 modules takes about a tenth of the CPU time (#2361).

## [0.47.0] - 2026-12-21

### Added

- `agentica lint` suggests `value.to_a` (`LINT-OPTIONAL-TO-A`) for a `case` with the arms `some(x) -> [x]` and `none -> []` (#2368).

### Changed

- `agentica check` over a folder or several files parses a module that many of them import about once, not once for each: less than half the CPU time on a project of 300 files.
- Unused heap pages go back to the system by default after a memory peak; `AGENTICA_GC_UNMAP=off` keeps them (#2349).

### Fixed

- `GC.start` returns the memory of a dropped peak when several schedulers run; it could keep most of it (#2360).
- `check` with a warm cache refuses what `--no-cache` refuses when a changed file gives a generic function of an unchanged module a type that its `JSON.encode` or `JSON.from` cannot take (#2277).
- `agentica repl`: `Enum.parse` knows the case names of its enum (it listed none and failed on every name).
- `agentica repl` starts under `AGENTICA_VM_TRACE=profile`: the profile is of the front end, and the session child leaves it out.
- `agentica repl`: a C struct by value, `Native.size_of` of one, and a native module that takes a struct or an enum no longer end the session with `bad native signature` (#2357).

## [0.47.0-beta.1] - 2026-12-20

### Added

- Set `AGENTICA_GC_UNMAP` to return unused heap pages to the system after a memory peak (#2339).
- `GC` module with `GC.start` (alias `GC.collect`) to collect and return free heap pages, and `GC.stat` (`GC.Stat` with `count`, `heap_bytes` and `free_bytes`) (#2340).

### Changed

- **Breaking:** `GC` is a reserved name: a type, module or constant with that name no longer compiles (#2340).

## [0.46.1] - 2026-12-19

### Fixed

- `Actor.call`, `Actor.await`, `Actor.poll` and `Actor.give_up` end at once with `actor: gone` (kind `actor.gone`) when the actor ends without answering (#2331).

## [0.46.0] - 2026-12-16

### Added

- The `text.encoding` error of bytes that do not decode (`Bytes.decode`, `String.from_bytes`, `File.read_text`, line reads, `HTTP.text`) holds the offset of the first bad byte in `details["byte"]`, so `data.slice(0, n)` decodes; `String.from_bytes` now says `invalid UTF-8 at byte N` (#2302).

## [0.46.0-beta.2] - 2026-12-16

### Added

- `TCP.remote_port(socket)` returns the port of the peer, `0` for a closed socket (#2318).
- `UDP` sends and receives unicast datagrams: `UDP.bind`, `UDP.send`, `UDP.recvfrom` (a `UDP.Datagram` with the sender), `UDP.local_port` and `UDP.close` (#2316).
- `Dir.sync(path, timeout_ms)` waits until a folder's entries are on the disk (fsync), so a file made, removed or renamed in it survives a power loss; on Windows it only checks the folder (#2177).
- `File.truncate(handle, size, timeout_ms)` writes the buffered output, then cuts the file to `size` bytes or extends it with zero bytes (#2177).
- `UDP.connect` gives a UDP socket one peer: `UDP.send(socket, bytes, timeout_ms)` sends to it, and `UDP.recvfrom` takes only its datagrams (#2316).
- A `@Derivation` function or another template may read `T.codec` and `JSON.schema(T)` of its type parameter, so `def from_json[T](text: String) -> Result[T] = T.codec.decode(text)` gives `User.from_json(text)` (#2297).

### Changed

- **Breaking:** `UDP` is a reserved name (#2316).
- `Path.replace` reports an I/O error of the flush of the folder after the rename instead of ignoring it (#2177).

## [0.46.0-beta.1] - 2026-12-15

### Added

- `@Derivation(group)` above a generic function `def f[T](value: T)` makes a derivation group; `@Derive(group)` gives a struct of the same file one method per function, `value.f` (#2291).
- A derivation function whose type parameter is in no parameter, such as `def row_schema[T]() -> String`, derives a method of the type: `User.row_schema`, `User.from_row(row)` (#2291).
- `@Derive(Alias.group)` derives a public group of an imported module, a package module or a module block, such as `@Derive(Orm.row)` (#2291).
- `refs` and `type-at` follow derivation groups in `@Derive(...)` and `@Derivation(...)`, and `outline` lists the derived methods of each struct (#2291).

### Changed

- **Breaking:** `Derivation` is a reserved name, as `Derive` is (`CHECK-REDEFINED-NAME`) (#2291).
- **Breaking:** `@Derive` above a def is `CHECK-UNKNOWN-ATTRIBUTE` (it was `PARSE-ATTRIBUTE-PLACE`) (#2291).
- **Breaking:** a member of a struct's name that no derivation gives, such as `User.foo(1)`, is `CHECK-UNKNOWN-METHOD` (#2291).

## [0.45.2] - 2026-12-15

### Fixed

- Several tasks that allocate at once (4 to 8) run as fast as on 0.44.0 again: libgc is back to release-8_2 with the lock spin hint on every platform; 0.45.0 had moved Linux and macOS to libgc's development line, which collects more often while the heap grows (#2305).

## [0.45.1] - 2026-12-15

### Fixed

- `T.build` takes a field's value from a `case` or an `if` with `else` at the end of its block when every branch ends with a value (#2296).

## [0.45.0] - 2026-12-15

### Added

- `comptime for field in User.members` runs its body once per field of a struct, with `field.name` and `value[field]` typed as that field (#2256, #2279).
- `comptime if` inside a `comptime for` keeps the branch whose condition holds for each field, such as `field.type == Int` or `field.name == "id"` (#2256).
- A generic function with comptime forms is checked once and run once per type its calls bind (#2256, #2279).
- `T.build do |field| ... end` builds a struct from one value per field, as a `Result[T]` that stops at the first error (#2256).
- `HTTP.left?(body)` tells an HTTP app that its client left before the answer went out, so a long job can stop (#2281).
- `std/derive`: `Derive.to_map`, `Derive.from_map` and `Derive.key` turn a struct into a `Map[String, String]` and back, and into a key (#2256).
- `@Derive(to_map, key, from_map)` above a struct gives it `value.to_map`, `value.key` and `User.from_map(map)` with no import (#2287).

### Changed

- **Breaking:** `Derive` is a reserved name: nothing can be called `Derive`, except `import Derive from "std/derive"` (#2287).
- **Breaking:** `comptime` is a reserved word; rename a variable, field or function called `comptime` (#2256).
- The Linux and macOS release binaries build the Boehm GC from its development line, and every archive ships its license as `licenses/bdwgc/LICENSE` instead of `NOTICE` (#2175).

## [0.44.0] - 2026-12-14

### Fixed

- A crafted `.agcb` with many field defaults and struct instances no longer makes the loader hang (#2231).

## [0.44.0-beta.1] - 2026-12-11

### Changed

- Young memory is on by default. Set `AGENTICA_GC_YOUNG=off` to disable it. Eight allocating tasks finished 48% sooner across schedulers, with HTTP server memory still around 40 MB (#2175).

## [0.44.0-alpha.1] - 2026-12-11

### Added

- Programs can now declare, check, and compile calls to `host module` functions for host VMs; a VM without the declared builtin rejects the bytecode at load time with exit `2` and `unknown builtin: <Module>.<fn>/<arity>` (#2241).

### Changed

- With `AGENTICA_GC_YOUNG=all`, a task that waits on I/O (a socket read, a keep-alive HTTP connection, a file or process job) no longer keeps its young memory while it waits: an HTTP server with 64 keep-alive clients peaks at about 40 MB instead of about 280 MB (#2175).

## [0.43.0] - 2026-12-11

### Fixed

- A program that runs out of memory or reaches `--max-heap` on several schedulers at once reports it once, not once per scheduler.

## [0.43.0-beta.1] - 2026-12-10

### Fixed

- A `File.read_line` or `File.read_bytes` whose task is cancelled while the read runs gives the line or bytes back to the handle, so the next reader of a handle that tasks share gets them (#2205).
- `File.read_line` and `File.read_bytes` in a cancelled task give `error("task: cancelled")` and leave the line or bytes for the next reader of a handle that tasks share (#2197).

## [0.42.2] - 2026-12-09

### Fixed

- A read whose task is cancelled no longer loses a line: `TCP` reads give back a line that arrived as the cancel landed, and `Process.read_line`, `read_bytes` and `channel_read_line` no longer take the output that comes after the cancel (#2170).
- A task cancelled during its turn no longer takes input in the reads it starts after the cancel: `Channel.recv`, `TCP.accept`, `TCP`, `Process` and stdin reads give `error("task: cancelled")` (`gets!` and `IO.read` stop the task) and leave the line or value for the next reader; an accept in a cancelled task takes no connection (#2170).
- On Windows, `Process.close` of a child that was ending at that moment no longer fails with `RUNTIME-PROCESS-CLOSE` (#2149).

## [0.42.1] - 2026-12-09

### Fixed

- Allocating tasks no longer stall on the garbage collector's lock on the Linux and macOS release binaries (#2175).

## [0.42.0] - 2026-12-08

### Added

- `File.sync(handle, timeout_ms)` writes a handle's buffered output and waits until the file's data is on the disk (#2172).

### Changed

- The Spanish pages of the documentation site are up to date with the English ones (#2168), and duplicated or stale notes are pruned from the docs (#2169).
- A release can be published without its macOS arm64 archive when GitHub gives that build no runner: the release notes say so, `SHA256SUMS` lists the four archives, and the archive and its line are added later (#2167).

### Fixed

- The `File.flush` docs no longer say it writes to the disk; `File.sync` makes data durable (#2172).

## [0.42.0-beta.2] - 2026-12-08

### Added

- `std/actor`: `Actor.poll(request, timeout_ms)` waits for a reply in slices and keeps the request open when the time runs out (#2155).

### Changed

- `std/actor`: a wait for a request that was given up (`await`, `poll` or `give_up` after a `give_up`, or after an `await` that timed out) gives `actor: given up` (kind `actor.given_up`) instead of `actor: timeout` (#2155).

### Fixed

- A type alias of an `Fn`, generic or not, is accepted as the last parameter after parameters with a default, so a block or `&name` fills it (`CHECK-DEFAULT-ORDER`) (#2159).
- `Term.decode` no longer does arithmetic on a null pointer when it closes an empty List (undefined behaviour found by UBSan) (#2154).

## [0.42.0-beta.1] - 2026-12-08

### Added

- `Task.monitor` returns a `Ref`, `Task.demonitor(ref)` removes that monitor, and `task.alive?` tells whether a task has not ended yet (#2138).
- `std/actor`: `Actor.Timeout(..., kind: Actor.TimeoutKind.Deadline)` runs the timeout when it is due, before the waiting messages; `Actor.give_up(request)` stops waiting for a request (#2137).
- `s.each_char` and `s.chars`: visit or list the characters of a String (#2123).
- `Task.trap_exit(channel) do |down| ... end`: the end of a linked task comes as a `TaskDown` message instead of failing the caller (#1954).
- `Task.link(task)` and `Task.unlink(task)` (#1954).
- `agentica doc DIR [-o OUT]`: a Markdown page for each module of a folder, and an `index.md` (#469).
- `JSON.decode(source, T, strict: true)` and `codec.decode(source, strict: true)`: an unknown key is an error with its key path (#2007).
- `OpenSSL.PKey`: key handles and Ed25519 signatures (`generate_key`, `new_raw_private_key`, `new_raw_public_key`, `read`, `sign`, `verify` and key methods); `IO.inspect` never prints secret bytes (#2082).
- `OpenSSL.PKey`: ECDSA P-256 signatures (`generate_key("prime256v1")`); `key.sign` now has the `random` effect label for every key type (#2082).
- `OpenSSL.PKey`: RSA signatures, PKCS#1 v1.5 (`sign`, `verify`) and PSS (`sign_pss`, `verify_pss`), with `digest: "SHA256"`, `"SHA384"` or `"SHA512"` (#2082).
- `OpenSSL.PKey.generate_key("RSA", bits: 2048)` makes RSA keys of 2048 to 16384 bits; `OpenSSL.PKey.read` refuses RSA keys outside that range (#2082).
- `OpenSSL.PKey`: X25519 and ECDH P-256 key agreement with `key.derive(peer_key)` (#2082).
- `key.sign` and `key.verify` on an EC or Ed25519 key halt with `RUNTIME-CRYPTO-DIGEST` for a digest the key does not sign with (#2082).
- `OpenSSL.PKey`: JWK import and export (`from_jwk`, `public_to_jwk`, `private_to_jwk`) and ES256 JWS signatures (`sign_jws`, `verify_jws`); `read` refuses RSA keys that are not one key of two primes (#2082).

### Changed

- **Breaking:** `std/actor`: a message carries an `Actor.Reply[R]` where it carried a `Channel[R]`, and `Actor.reply` gives `false` when the caller has ended (#2139).
- `agentica repl` is faster: an entry after a few hundred `def`s takes about a third of the time (#1817).
- A task starts with a small stack that grows as it calls deeper: a pending `Task.monitor` notice takes about 2 KB instead of 14 KB (#2142).

### Fixed

- A cancelled read of a stdin that the VM cannot open again (a terminal after `su` or `sudo -u`, or no `/proc`) no longer takes the bytes typed after the cancel (#2016).
- On Windows a cancelled read of stdin (a console or a pipe) no longer takes the input that comes after the cancel (#2016).

## [0.41.0] - 2026-12-02

### Added

- `agentica test --format progress|failures|documentation`: one character for each test, or only the failures, instead of a line for each (#2100).
- `File.binread(path)`: a whole file of at most 16 MiB as `Bytes`, in one pool job (#2092).
- `System.executable()`: the absolute path of the running `agentica` binary (#1702).
- `Test.skip(reason)`: a `*_test.agc` test ends as skipped, shown as `SKIP` and counted under `skipped` (#2060).

### Changed

- `Regex.replace` is faster with a template that has no `$`: it is no longer parsed on each call (#2093).

### Fixed

- A workspace member can ask for a sibling by `version`: it is read in place instead of `PKG-VERSION-UNSATISFIED`, and different pins of one member no longer conflict (#1989).
- A repeat `agentica check` uses its cache when a default names a long string constant of an imported module, so it is faster than the first run (#2071).
- `File.read_text` of a device that reports size 0 (`/dev/zero`) reads to its end or the limit instead of one byte (#2092).

## [0.41.0-beta.1] - 2026-12-02

### Added

- `Optional#to_a`: `[x]` for `some(x)`, `[]` for `none` (#2072).
- `Bytes.index(byte, from = 0)` and `Bytes.to_i(start, length)`, with no copy (#2076).

### Changed

- **Breaking:** JSON writes a nullary enum as its variant name (`"Fast"`); `JSON.decode` still reads the old `{"tag": ...}` form (#2008).
- **Breaking:** a timeout or sleep written as a number (or a constant of one) below what the builtin takes is `CHECK-INVALID-DURATION` (#2075).
- **Breaking:** the same check covers `Actor.cast`, `send`, `call` and `stop` (#2085).
- Compiled code reads `Bytes.length`, `b.size` and `b[i]` with no call: a byte loop runs about twice as fast (#2076).
- The collector allows about twice the live data between collections (at most 256 MiB; `AGENTICA_GC_HEAP=0` turns it off) (#2077).

### Fixed

- **Breaking:** `std/http` sends a caller's `Proxy-Authorization` only to the proxy, never to the target (#2086).

## [0.40.0] - 2026-11-30

### Added

- `agentica compile FILE -o OUT` warns `PKG-NATIVE-STORED` for each native library it stores by its cache path, which must travel beside the `.agcb` (#1753).
- `agentica run -- x.agcb` looks for a stored native library beside the `.agcb` first, and warns about a `[native]` library that `Native.load` could not open (#1753).
- A package may keep its modules in a `src/` folder: `pkg/NAME/x` is `src/x.agc` of the package when it has a `src/` folder, and imports do not change (#2024).
- `agentica test --test-timeout-ms N` sets the time of each test and each scenario, 30,000 ms by default (#2057).
- A line that starts with `|>` continues the line before it, so a pipe can span lines without parentheses; `agentica fmt` uses that form (#2043).

### Changed

- **Breaking:** a 0.39 VM rejects a `.agcb` built by 0.40 that loads a `[native]` library (#1753).
- **Breaking:** `HTTP.download` takes `HTTP.ClientOptions` in the place of an `HTTP.Client` and makes its own connection (#1772).

### Removed

- **Breaking:** the `std/http` connection pool is removed (`HTTP.client`, `HTTP.close_client`, `HTTP.get`, `HTTP.post`, `HTTP.request`, `HTTP.Client`); use `HTTP.get_response`, `HTTP.post_response` or the `http-client` package (#1772).
- **Breaking:** `std/utc` is removed; use the builtin `Time` (#2027).

### Fixed

- A cancelled `HTTP.download` no longer leaves its hidden `.agc-part` file behind (#1875).
- `type-at` and go to definition on a module alias answer the imported file (`kind` `module`), and a name of an import list answers its declaration (#2055).

## [0.40.0-beta.2] - 2026-11-26

### Added

- `File.copy(from, to)` copies a file with its permission bits, in one step (#1422).
- `System.hostname()` gives the host name of the machine (#1422).
- `File.open(path, "temp")` makes a file that is removed when the handle closes (also when its task is cancelled or the run ends) unless its path was moved away first (#1875).
- A native module reads a `List[Float32]` in place as C floats and makes one from a C array, with no term per item (`an_float32_run`, `an_float32s`, C API 1.6) (#2031).

## [0.40.0-beta.1] - 2026-11-26

### Added

- `Archive.Options(keep_mode: true)` keeps the permission bits of each TAR file `extract_tar` writes (#1864).
- `File.chmod(path, mode)` sets the permission bits of a file or directory (#1864).
- `File.symlink` and `File.readlink` make and read symbolic links; a system without the right gives `io.unsupported` (#1866).
- `Color.values` and `Color.parse(text)` for enums without payloads, and `value.name` for any enum value (#1847).

### Changed

- A `List[Float32]` is stored packed, 4 bytes per item instead of 16 (#2019).
- **Breaking:** a file error with errno `ENOTSUP` or `EOPNOTSUPP` has kind `io.unsupported`, not `io.failed` (#1866).

## [0.39.1] - 2026-11-26

### Fixed

- A cancelled `IO.read_bytes` or `IO.gets` on standard input no longer reads the bytes that arrive after the cancel on Linux and macOS: they stay for the next reader, such as a child process (#2013).

## [0.39.0] - 2026-11-25

### Added

- `agentica lint` suggests one layer (`LINT-NESTED-WRAPPER`) for a `Result[Result[T]]` or `Optional[Optional[T]]` written in a signature, field or alias (#1822).
- `agentica refs` reports a name in an import list (kind `import`) or a re-export (kind `export`), so a rename reaches them (#1750, #1997).
- `Terminal.tty?`, `Terminal.raw`, `Terminal.size` and `System.Signal.Winch` on Linux, macOS and Windows; the terminal mode is restored at exit (#1862).
- `Term.decode(bytes, Type)` reads what `Term.encode` writes back into a struct or enum, and an error gives the path of the first bad value (#994).
- `Term.encode(value)` writes a value as deterministic CBOR (RFC 8949), with size limits (#994).

### Changed

- `agentica --json compile` writes unreadable files and folders, and a folder with no `main.agc`, as JSON diagnostics; with no FILE, one unreadable folder no longer stops the others (#1743).
- `agentica --json check` of an unreadable file writes a `QUERY-USAGE` JSON diagnostic, as `compile` does (#1993).
- **Breaking:** `Term` is a reserved type name (#994).
- **Breaking:** `Terminal` is a reserved type name (#1862).

## [0.38.0] - 2026-11-25

### Added

- `Float32`, IEEE 754 binary32, with its literals, arithmetic, text, conversions and JSON (#984).
- `UInt64`, the unsigned 64-bit integer, with its arithmetic, conversions, JSON, `Map` keys, `Set` elements and sorting (#984).
- `Int8`, `Int16`, `Int32`, `UInt8`, `UInt16` and `UInt32`: literals typed by their place, operators, bit and wrapping methods, range-checked conversions, and JSON (#984).
- `BDD.run` takes `hooks:` with `before_all` and `after_all`, run once per `--jobs` worker, and `BDD.feature_state` gives each scenario its result (#1459).
- `Task.spawn_link` starts a task linked to its caller (#1916).
- `o&.name` and `o&.name(args)` read through an Optional (#1947).
- `agentica COMMAND --help` (and `-h`) prints that command's usage (#1928).
- `agentica add NAME URL --version REQ` and `version = "~> 0.8"` take the highest git tag that matches, and packages that share a repository meet in one tag (#1147).
- A method call's `{ ... }` block works in the head of an `if`, `elsif`, guard, `while`, `for` or `case`, and `agentica fmt` writes it so (#1924).
- `bytes.incomplete_utf8_length` counts the bytes that cut a UTF-8 character at the end (#1789).
- `JSON.encode`, `JSON.decode` and `JSON.schema` take the narrow integer types, with a range check on decode and `minimum` and `maximum` in the schema (#984).

### Changed

- An integer or float literal argument of a generic call takes the type that another argument gives the type variable (#1971).
- **Breaking:** a float literal that rounds to infinity, such as `1e309`, is `CHECK-FLOAT-RANGE` (#984).
- **Breaking:** `Int8`, `Int16`, `Int32`, `Int64`, `UInt8`, `UInt16`, `UInt32`, `UInt64`, `Float32` and `Float64` are reserved type names (#984).
- **Breaking:** `std/binary` uses the sized types, and its writers return `Bytes` with no `Result` (#984).
- **Breaking:** `Float.to_bits` returns a `UInt64` and `Float.from_bits` takes one (#984).
- **Breaking:** `Float.to_bits32` and `Float.from_bits32` are removed: use `Float32.to_bits` and `Float32.from_bits` (#984).
- With the JIT, loops of `UInt64` arithmetic and comparisons are compiled (#1976).
- `Result.unwrap_or` types an integer or float literal default by the Result's value (#984).

### Fixed

- `agentica add NAME URL --tag NAME-X.Y.Z` with no `--subdir` fetches the tag once, so the folder it picks and the commit it locks come from the same fetch (#1839).
- Checker messages and `agentica help std/http.serve` write std/http and std/logger types as the file imports them, one style for each (#1431).

## [0.37.0] - 2026-11-23

### Added

- Native API 1.5: a native module function marked `AN_FRESH` makes resources that do not come from its arguments, so a `Native.arena` that returns one keeps it alone (#1932).
- `agentica init [NAME]` starts a project: it writes `agentica.toml` (the name and the running version) and a `main.agc` hello world, and never changes an existing manifest (`PKG-MANIFEST-EXISTS`) (#1759).
- `Math.exp`, `Math.log`, `Math.log10`, `Math.sin` and `Math.cos`, as in Ruby; `log` and `log10` of a negative number stop with `RUNTIME-INVALID-NUMBER` (#1925).
- `Channel.close(channel, error)` closes with a reason: senders, and receivers once the values left are taken, get that error in place of `error("channel: closed")` (#1790).
- `Channel.new` with no capacity makes an unbounded channel, as Ruby's `Queue.new`: a send to it never waits (#1933).
- `File.seek(handle, offset)` moves a read handle to a byte offset, so a program can read one part of a large file (#1927).
- `Ref.new()` returns a `Ref`, a token unique in the run that equals only itself, like Erlang's `make_ref()`. A `Ref` is a `Map` key or `Set` element, and `sort` and `sort_by` order Refs by when they were made (#1923).

### Fixed

- `CHECK-ARITY` lists the arities in ascending order (`expects 0 or 1 argument(s)`), and the help of "expected Ref, found Ref" tells a module's `Ref` from the file's own.

## [0.36.0] - 2026-11-23

### Added

- `agentica test --max-steps N|unlimited` sets the step budget of each test and scenario (default 1,000,000); `agentica --max-steps N test` now applies instead of being ignored (#1917).

## [0.35.1] - 2026-11-20

### Added

- The documentation site is available in Spanish at `/es/`, with a language selector in the header (#1886).
- A Spanish page shows a note when its English page changed after the translation (#1886).

## [0.35.0] - 2026-11-19

### Added

- `==` and `!=` compare two `JSON.Value`s: object keys in any order, numbers by value (`1 == 1.0`); `Test.eq` compares the same way (#1878).
- `Process.pid(p)` gives the OS process id of a child (#1868).
- `System.program_name()` gives the path of the main program as it was given (#1869).
- `Path.replace(from, to)` renames a file over another in one step (#1865).
- `agentica add NAME OWNER/REPO` takes a GitHub repository, and a tag `NAME-X.Y.Z` with no `--subdir` takes the folder `NAME` when the package is there (#1833).
- `Time.Date`, `Time.TimeOfDay`, `Time.NaiveDateTime` and `Time.DateTime`: dates and times as checked builtin records (#985).
- `Time.at`, `Time.at_us` and `Time.now` give a `Time.DateTime`, with offsets, `to_i`, `to_us`, `getutc` and `getlocal` (#985).
- `x.iso8601` writes any `Time` type, and `Time.Date.iso8601(text)` and the like read it back as a Result (#985).
- Date arithmetic and queries: `add_days`, `add_us`, `days_between`, `us_between`, `cwday`, `yday` and `Time.compare` (#985).
- `x.strftime(format)` writes a `Time` type with a subset of Ruby's directives (#985).
- A dependency can be a whole workspace repository under one name: `finn = { git, tag, workspace = true }`; `agentica add NAME URL --tag TAG --workspace` writes it (#1850).
- `agentica install` fetches the packages of one repository, pin and commit with one `git fetch` (#1850).
- Install with Nix: getting started has a flake that fetches the release archives.

### Changed

- **Breaking:** JSON objects keep their key order: `JSON.from`, `JSON.parse` and the like no longer sort keys, so `JSON.encode(JSON.parse(x))` is not canonical; use `==` on the parsed values (#1760).
- **Breaking:** `--json` diagnostics and reports list their keys in field order (#1760).
- **Breaking:** `HTTP.download`, `HTTP.read_body` and `HTTP.open` have no body limit by default (#1865).
- `HTTP.download` writes a hidden `.agc-part` file and replaces `path` in one step after a clean end, with an optional `sha256:` check (#1865).
- **Breaking:** a 0.34 VM rejects a `.agcb` built by 0.35, because nearly every one holds the new `RUNTIME-CASE-NO-MATCH` trap (#1823).
- **Breaking:** log times have six fraction digits (`2026-10-12T10:15:02.345000Z`, was `.345Z`) (#985).
- A source of `agentica add` that is neither an `https://` URL nor `OWNER/REPO` is `PKG-SOURCE-INVALID` (exit 1), no longer a usage error (exit 2) (#1833).

### Deprecated

- `std/utc`: use the builtin `Time`; it is removed in 0.36.0 (#985).

### Fixed

- A program whose standard output or error loses its reader (`prog | head`) ends quietly with status 141 instead of a `RUNTIME-INTERNAL` error (#1455).
- A `case` that matches no arm fails with the new `RUNTIME-CASE-NO-MATCH` at the case instead of going on with a stale value (#1823).

## [0.34.2] - 2026-11-18

### Fixed

- A task cancelled while `HTTP.get_response`, `HTTP.post_response` or a call on an `HTTP.client` waits for the answer closes the connection at once, instead of when the server answers; a pooled connection does not go back to the pool (#1860).

## [0.34.1] - 2026-11-17

### Changed

- `JSON.parse` and `JSON.decode` now read `-0.0` (and `-0e5`) as `-0.0`, no longer `0.0`, so every finite `Float` round-trips through JSON, as in Python; this changes the documented rule (#1639).

### Fixed

- A `case` whose nested patterns cover every value, such as `ok(ok(n))`, `ok(error(_))` and `error(_)` on a `Result[Result[Int]]`, is no longer `CHECK-NON-EXHAUSTIVE-CASE` (#1794).
- `agentica repl` reads an imported file again after it changes on disk, instead of refusing every later entry with `REPL-REFUSED` (#1815).

## [0.34.0] - 2026-11-17

### Added

- `agentica repl` runs entries one at a time over a session in which names, declarations and tasks live on; `--json` answers each entry for agents (#1463).
- Prebuilt native modules: `[native.NAME] prebuilt` names the files a package author built, `install` downloads the host's file, and a run uses it with no C compiler; `[native_policy]`, `--native-build` and `--native-prebuilt-only` choose per module (#1168).
- `HTTP.ClientOptions` has `connect_to`, an IP address every connection goes to instead of the URL host (#1556).
- `HTTP.ClientOptions` has `connect_timeout_ms` (10 s) and `read_timeout_ms` (300 s per wait for body bytes) (#1710).
- **Breaking:** a connect ends after `connect_timeout_ms`, and `timeout_ms` no longer bounds each read of `open`, `start` and `upload`: set `read_timeout_ms` (#1710).
- A parameter or field default may be the bytes of a string literal, `body: Bytes = "".bytes` (#1777).
- `bytes.scrub(replacement = "�")` reads UTF-8 that may hold bad bytes, for logs and process output (#1762).

### Changed

- Every lossy UTF-8 decode gives one replacement per invalid sequence, as Python does, instead of one per byte (#1762).
- **Breaking:** `Zlib.gunzip` and `lazy.gunzip` decode every member of a gzip file, and `Archive.extract_tar` reads a multi-member `.tar.gz` as one stream (#1788).
- The `std/http` client accepts HTTP/1.0 responses, and HTTP/1.0 proxies for CONNECT (#1776).
- The documentation moved to https://www.agentica-lang.com/agentica/ (the old links redirect), with breadcrumbs, an example switcher on the front page, and the current look for every version.

### Fixed

- `agentica install` replaces a `deps/NAME` folder whose manifest is not the locked one, so a lock bump of only a manifest no longer ends in `PKG-SOURCE-CONFLICT` (#1770).
- `CHECK-UNUSED-VARIABLE` no longer fires on `count = try step(count)` or `count = step(count).unwrap!` in a loop (#1793).

## [0.33.2] - 2026-11-17

### Fixed

- The bytecode cache works for a program that imports a file with a module block (`module Name ... end`), such as agentica-tui: it compiled again on every run (#1784).

## [0.33.1] - 2026-11-17

### Fixed

- `PKG-LOCK-MISSING` for a manifest with native downloads says to run `agentica update`, not `agentica install`, which never writes the lock (#1758).
- `agentica fmt` is about three times faster on large files (#1751).

## [0.33.0] - 2026-11-16

### Added

- `Process.spawn` with `pty: true` runs a program on a pseudo-terminal, and `Process.resize` sets its size; Linux and macOS (#1733).
- A run that compiles its program says `Compiling FILE…` on a terminal, and `agentica compile` with no `-o` fills the bytecode cache ahead for every `main.agc` under the working folder (#1735).
- `Actor.send` and `Actor.await` split `Actor.call` in two, so a caller can ask several actors first and await each answer later (#1571).
- The errors of file and network builtins carry `details`: `"path"` for file calls (`"to"` for `Path.rename`), `"host"` for network calls (#1510).
- `Native.arena do ... end` closes, when its block ends, the native resources and buffers the block opened, except those its value holds (#1091).
- `Bytes.build do |out| ... end` builds one `Bytes` from many parts with no copy in between (#1361).
- Native API 1.4: `an_error_kind` and `an_get_error` make and read errors with a kind and details; 1.3 modules still load (#1510).

### Changed

- A `compute def` or dirty native call right after another costs about 3 µs in place of 15 to 25 µs (#1120).
- With the JIT, loops that test lines against literals run faster, and the block of a `Lazy` terminal is compiled (#1223).
- The `gc` trace reports allocation per scheduler and the stop-the-world time and pauses (#1698).
- `agentica FILE.agc` starts a cached program without loading the compiler, about 16 ms in place of 48 ms on Linux (#1471).
- An `Int` in an interpolation prints faster, and interpolation into `Bytes` and `Bytes` concatenation copy less (#1361).
- Many tasks waiting on one busy task no longer run slower with more scheduler threads (#1362).
- `ATS.get`, `has_key?` and the read of `push` take no lock, so readers scale with the schedulers (#1625).
- With several schedulers, TCP and TLS reads and sends run on the task's scheduler: faster streams and HTTP(S) servers (#1188, #1197).
- `TCP.write` and `TCP.flush` buffer on TLS sockets too (#1713).
- `agentica FILE.agc` no longer searches `PATH` for the C compiler at each start of a cached program with no native module (#1551).
- The interpreter runs programs 4 to 6% faster, and `check` and `compile` of a large program 5 to 7% faster (#1001).
- Text work is faster: UTF-8 checks, `String.split`, case changes, character counts and `JSON.parse` (#996).
- A `Float` turns into text about 10 times faster, and `String.to_f` and `JSON.decode` read numbers to the nearest `Float`; on Windows a few values print and read differently (#1682).
- `agentica compile` of a large cached program is about 15% faster (#1683).

### Fixed

- `String#downcase` picks the final sigma as Python does: `"ßΣ".downcase` is `"ßς"` (#1704).
- Loops that parse large JSON arrays or build large lists are much less likely to hit `--max-heap` on macOS arm64 and Windows (#1681).
- `JSON.decode` and codecs give a field's default for a missing key, and `JSON.schema` leaves such a field out of `required` (#1739).

## [0.32.0] - 2026-11-15

### Added

- `JSON.decode`, `JSON.schema` and `.codec` take generic struct instances (`Box[Int]`) (#748).
- `Actor.inbox` gives the running actor its own inbox (#1525).
- `List.count` takes a block, as Ruby's `xs.count { |x| ... }` does (#1590).
- `List.tally`, `List.group_by` and `Range.group_by` take `Bytes` keys (#1596).
- `--max-heap SIZE` ends a run whose memory would grow past `SIZE` with `RUNTIME-HEAP-LIMIT`, exit code 70 (#1113).
- `ATS.clear(table)` removes every key of a shared table in one step (#1108).
- `TCP.write` no longer waits for a slow peer; `TCP.write_limit` and `TCP.flush` control the write buffer (#1188).
- `std/heap`: an immutable priority queue of any type (#989).
- `ATS.push(table, key, value)` appends to the list of a key in one atomic step (#1442).

### Changed

- **Breaking:** `agentica test` runs the scenarios of each `--jobs` slot in one worker process, about 5 times faster; state made before `BDD.run` or set by a step is now shared by the scenarios of a worker, and `--isolate` gives each scenario its own process (#1465).
- `std/http`: a chunked stream and a chunked `HTTP.upload` send the pieces that wait together as one chunk, several times faster.
- Loops that call builtins such as `Map.get` are up to 17% faster on Linux and macOS (#1599).
- Loops that read lists by index are up to 11% faster (#1123).
- Loops of Int arithmetic and compares are up to 15% faster on x86-64 (#1123).
- `std/cache`: dropping a generation and `Cache.clear` take a short time whatever the size (#1108).
- `ATS` tables are hash tables: writes are 5 to 8 times faster and `get` is O(1); `keys` and `to_map` now copy the table, O(n) (#1442).

### Fixed

- `HTTP.open` returns an ended stream, not `RUNTIME-HANDLE-NOT-OWNED`, when the response has no body and the server closes (#1654).
- `std/http` no longer sends a head that its own parser refuses: the header limits count the lines the client and the server add (#1646).
- `std/cache`: a task cancelled while it took over a stalled drop no longer stops the cache from dropping entries (#1616).
- `JSON.decode`, `JSON.schema` and `.codec` take a struct or enum field of an aliased type (#1623).
- `none` in the block of `Range.map`, `Lazy.map`, `flat_map` and a nested `map` takes the expected Optional type (#1595).

## [0.32.0-alpha.2] - 2026-11-14

### Changed

- On Linux hosts whose exact clock is a system call (`hpet`), a channel timeout of a second or more may end up to two ticks and 2 ms late (#1581).
- Channel messages between tasks scale with the schedulers: a send or a receive no longer takes the runtime's one lock (#1581).

### Fixed

- A declaration named like a builtin function, a reserved type or an earlier declaration (`CHECK-REDEFINED-NAME`) has a help that says which (#1588).
- `PKG-LOCK-MISSING` says to run `agentica update` to write `agentica.lock` (#1567).
- `agentica check` over several files shows a problem of an imported file once, and counts it once (#1566).
- `std/analysis`: `Analysis.bodies` gives the arguments of a call in the order they run, each `name: value` as a `named` node, and no `default` placeholders (#1594).

## [0.32.0-alpha.1] - 2026-11-14

### Added

- `Process.poll_line(p, timeout_ms)` reads a line, and a timeout keeps the program (#997).
- `System.subscribe` gives a channel that receives the listed signals, and `System.signal_number` a signal's number (#1477).
- `HTTP.shutdown(server, timeout_ms)` stops a server gracefully, letting requests in flight finish (#1479).
- `Process.signal`, `Process.signal_group` and `Process.spawn_group` signal a child or its process group, and `System.signal` signals another process on Linux (#1478).
- `agentica help File.Info` prints a builtin type, and `agentica help --json` lists them (#1532).
- `JSON.node(value)` gives a `JSON.Node` enum to walk JSON of unknown shape with `case` (#1115).
- `std/analysis`: `Analysis.bodies(session, "std/binary")` reads a `std/` module as the binary carries it (#1159).
- `std/analysis`: a `call` node of `Analysis.bodies` has the `type_args` of a generic function or builtin (#1159).
- `std/analysis`: each function of `Analysis.bodies` says whether it is `pure`, and why not in `impure`, through every call (#1159).
- `std/analysis`: `Analysis.bodies` gives the bodies of the prelude functions that the calls of builtins written in Agentica run (`List.sum`, `File.foreach`), named in each `call` node's `prelude` (#1159).
- `std/analysis`: `Analysis.bodies` describes every node: loops, collections, structs, variants, fields, function values, lambdas, ranges and constants have their own kinds, and none is `other` (#1159).
- `std/actor`: `Actor.Timeout`, a receive timeout that wakes an actor when no message came in time (#1523).
- `format("%-8s|%6.2f|%03d|%x", name, price, n, n)`, Ruby's `format`, with a format string literal that `check` reads (`CHECK-FORMAT-SPEC`, `CHECK-FORMAT-LITERAL`) (#982).
- Test-only dependencies: `group = "test"` in `agentica.toml` (#1196).

### Changed

- **Breaking:** `format` is a builtin function, so a `def format` is `CHECK-REDEFINED-NAME` (#982).
- **Breaking:** `SIGUSR1`, `SIGUSR2` and `SIGQUIT` stop the program as `SIGTERM` does (`SIGQUIT` exits 131) (#1477).
- **Breaking:** `std/actor`: `Actor.reply` gives a `Bool`, and a call that times out closes its reply channel (#1523).

### Fixed

- A hand-made `.agcb` that interpolates a bad Error fails with `RUNTIME-INTERNAL` under the JIT too (#1561).
- The bytecode cache finds the C compiler as the native build does (#1476).
- `format`: leading zeros of a precision no longer count as digits, so `%.000001f` is `%.1f` (#1557).
- `System.subscribe`: a listed signal that was ignored when the program started stays ignored, and the call subscribes the others instead of failing (#1533).
- On macOS, with more than one scheduler, a stop signal after a task crash stops the program again (#1529).
- A printed record or enum of a std module takes the first alias the project writes (#1456).

## [0.31.2] - 2026-11-14

### Fixed

- A hand-made `.agcb` that interpolates a bad Error fails with `RUNTIME-INTERNAL` under the JIT too (#1561).
- On macOS, with more than one scheduler, a stop signal after a task crash stops the program again (#1529).
- `none` in a `map` block takes the Optional item of the expected list type (#1579).
- `List.uniq` takes `Bytes` items, as `Set.new` does (#1577).
- `r.error?` on a Result says that a Result has `ok?`, not to unwrap it (#1578).

## [0.31.1] - 2026-11-13

### Fixed

- The `location` of an error that a function of an `extern module` block returns is the place of the call, not of the declaration (#1466).
- `Task.monitor`: a notice that finds its channel full goes in past the capacity instead of being dropped, and a crash seen only through a monitor of a `TaskRef` (`Task.current`) is now reported as not observed (#1522).

## [0.31.0] - 2026-11-13

The first stable release since 0.30.1, with the changes of `0.31.0-alpha.1`
below.

### Added

- A `private` line in a struct body makes the fields after it private to the
  module that declares the struct (`CHECK-PRIVATE-FIELD`, #1344).
- A `private` line in a file or a module block makes every declaration above
  it public and every one after it private, as in Ruby (#1502).
- `agentica = "0.31.0"` in `agentica.toml` names the oldest Agentica a project
  or package needs; an older one stops with `PKG-AGENTICA-TOO-OLD` (#1469,
  #1474).
- A failed Result holds an `Error` record with kind, message, code, details,
  cause and `location`; `error(e)` passes one on as a Result of another type
  (#671).
- `error("unique failed", kind: "db.constraint", code: 19)` sets the kind,
  code, details and cause, and `e.is_a?("db")` matches a family of kinds
  (#671).
- Calls take named arguments after the positional ones, for any function:
  `check(gen, verbose: true)` (#1163).
- `agentica refs` and `type-at` follow a `name:` at a call to its parameter
  (#1497).
- `agentica lint` marks a kind that a builtin family does not have, such as
  `e.is_a?("io.notfound")`, as `LINT-ERROR-KIND` (#671).

### Changed

- Builtin and `std/` parameters have full names for named arguments:
  `list.map(block: ...)`, not `f:` (#1503).
- **Breaking:** the errors of the builtins have kinds such as `io.not_found`,
  `net.timeout` and `argument`, and an OS error has its errno as `code`:
  `==` with `error("same text")` and `e.kind == "error"` no longer match, so
  branch on `e.kind` or `e.is_a?`, not on the message (#671).
- **Breaking:** the errors of `std/` have kinds too (`http.too_large`,
  `toml.parse`, `regex.syntax`, ...), so `==` with `error("same text")` no
  longer holds for them (#671).
- **Breaking:** a call that `--deny-env`, `--deny-fs`, `--deny-net`,
  `--deny-run` or `--sandbox` refuses returns an error of kind `denied.env`,
  `denied.fs`, `denied.net` or `denied.run`; `e.is_a?("denied")` matches all
  four (#671).
- **Breaking:** `export` before a declaration is `PARSE-UNEXPECTED-TOKEN`: a
  declaration is public unless it comes after `private`, and `export
  Alias.name` still re-exports a name (#1502).
- **Breaking:** a file with no `private` is public as a whole (it exported
  only what it marked before), and an `import` after a re-export is
  `CHECK-DECL-ORDER` (#1502).
- `agentica outline` prints `private ` before a private declaration, and a
  re-export as `export Alias.name` (#1502).
- **Breaking:** `error(e)` in a `case` binds an `Error`, not a String: use
  `e.message` for the text; `e.inspect` and `JSON.encode(e)` show the record.
- A size limit of the HTTP client and server is `http.too_large` (code 431 for
  a head, 413 for a body), not `http.protocol` (#1499).
- `BDD.given_program` compiles each program once per run (#1458).
- `agentica compile` reads and writes the bytecode cache as a run does, so it
  creates `_build/`; the cache keys on the C compiler a native build would
  run.
- **Breaking:** `Json` and `JsonField` are `JSON.Value` and `JSON.Field`
  (#1182); the old names are unknown.
- **Breaking:** `FileInfo` and `FileHandle` are `File.Info` and `File.Handle`
  (#1182); the old names are unknown.
- **Breaking:** `ProcessOutput` is `Process.Output` (#1182); the old name is
  unknown.
- **Breaking:** `Socket` and `Listener` are `TCP.Socket` and `TCP.Listener`
  (#1182); the old names are unknown.
- **Breaking:** `TlsContext`, `TlsClientOptions` and `TlsServerOptions` are
  `TLS.Context`, `TLS.ClientOptions` and `TLS.ServerOptions` (#1182); the old
  names are unknown.
- **Breaking:** `TestCase` is `Test.Case` (#1182); the old name is unknown.
- **Breaking:** `Profile.measure` and `Profile.steps` are
  `System.Profile.measure` and `System.Profile.steps` (#1182); `Profile` is
  unknown.
- Old Agentica names (`Digest.sha256`, `LogEvent`, `HttpRequest`,
  `HTTP.listen`, `Native.string_at`, `JSON.Codec`) get no migration hint, only
  the usual did-you-mean.

### Fixed

- A run or `compile` with `--front-end FILE` no longer reads or writes the
  bytecode cache, which could give the program that another front end compiled
  (#1489).

## [0.31.0-alpha.1] - 2026-11-12

### Added

- Lambdas: `->(x) { x + 1 }` is a function value; `-> { 42 }` takes no
  parameters.
- A lambda shows as `lambda` in a stack line, a profile and `std/analysis`.
- A block or lambda parameter without a type takes it from its uses in the body
  when they allow only one.
- A program may name a type `Header`, `HttpRequest`, `HttpResponse`,
  `HttpClient`, `HttpServer`, `HttpClientOptions`, `HttpServerOptions` or
  `HttpWire` (an enum `HttpWire` stays an error).
- A call without arguments drops its `()` before a block: `run do ... end`,
  `xs.map { |x| x * 2 }`; `agentica fmt` removes the empty `()`.
- A lambda in a call's parentheses is its block: `xs.map(->(x) { x * 2 })`.
- A pipe step may name a method of the value: `xs |> map(f) |> sum()`; a
  function of the program with the same name wins.
- `agentica lint` suggests a pipe for a method chain of three or more steps
  that passes lambdas (`LINT-LAMBDA-CHAIN`).
- `s.edit_distance(other)` (Levenshtein) and `s.jaro_winkler(other)`.
- The nested builtin names are accepted next to the old ones: `File.Info`,
  `File.Handle`, `JSON.Value`, `TCP.Socket`, `TLS.Context`, `Test.Case` and
  more (#1182).

### Changed

- **Breaking:** `agentica test --jobs N` runs the scenarios of one file as
  separate jobs: ones that share a port, a path or a DB need `--jobs 1`
  (#1458).
- **Breaking:** a builtin has only its Ruby name: `trim`, `to_int`,
  `contains?`, `String.from_int`, `String.join` and the like are errors whose
  help names the Ruby form (`strip`, `to_i`, `list.join`, ...).
- **Breaking:** the HTTP types are `HTTP.Request`, `HTTP.Response`,
  `HTTP.Header`, `HTTP.ClientOptions`, `HTTP.ServerOptions`, `HTTP.Client` and
  `HTTP.Server` of `std/http`; the old names are errors with a help.
- **Breaking:** the child channel of `Process.spawn_channel` is a pipe per
  direction on every system (fd 3 and fd 4 for a child that is not Agentica).
- **Breaking:** nothing chains after the `end` of a `do` block
  (`CHECK-CHAIN-AFTER-END`); use braces or bind the result first.
- Diagnostics, `help`, `doc`, `outline` and `type-at` write the HTTP and
  logger types as a program does, and `symbol` and `refs` find them by those
  names.
- **Breaking:** `Error` is a reserved type name, for the coming builtin error
  record (`CHECK-REDEFINED-NAME`).

### Fixed

- A system error message with bytes that are not UTF-8 is a valid String.
- A printed logger value shows `Logger.Level.Info` and `Logger.Event(...)`.
- A printed record or enum of a std module shows its import alias:
  `HTTP.Download(...)`, `Toml.Value.Int(1)`.

## [0.30.1] - 2026-11-11

### Fixed

- A guard (`return x if c`), a `case` or a `while`/`for ... do` inside a `do`
  block within `[...]`, `(...)` or `{...}` no longer fails with
  `LEX-UNMATCHED-DELIMITER` or a parse error, so `agentica fmt` can write it.

## [0.30.0] - 2026-11-11

### Added

- `DNS.lookup(host)` gives the IPv4 and IPv6 addresses of a host name.
- `TCP.recv_bytes(socket, max_bytes)` without a timeout waits with no limit.
- Module blocks: `module Name ... end` holds several modules in one file, and
  `export module` makes one importable.
- A `case` arm takes several patterns: `"ex", "px" -> ...`.
- `+` joins two lists: `[1] + [2]`.
- A struct field may be named `error`, `ok`, `some` or `none`.
- A reserved word used as a name is `PARSE-RESERVED-WORD`, with a help.
- A constant may be a table (`ATS`), one per run, shared by every task.
- `channel.address` gives an `Address[T]`, a send-only reference that is data.
- `std/actor`: actors with `cast`, `call` and `stop`.
- `std/supervisor`: starts actors and restarts one that crashes (one for one).
- A builtin is a function value: `[1, 2].map(&Int.to_s)`.
- A range has the Enumerable methods of List: `(0...n).map`, `sum` and more.
- `Test.eq` shows a `Bytes` as quoted text.
- A program may name a type `RegexEngine` or `Std`, and a struct `LogRegistry`.

### Changed

- **Breaking:** `LogEvent` and `LogLevel` are now `Logger.Event` and
  `Logger.Level` of `std/logger`; a value prints as `LogRegistry.Level.Info`.

### Fixed

- On macOS x86_64, a native call through `an_blocking` could lose a value to
  the collector.
- Running out of memory (a low `ulimit -v`) ends with `agentica: out of memory`,
  not `internal GC error`, an abort or a `cannot read` error.

## [0.29.0] - 2026-11-10

### Added

- The last expression of a function is its value, also in the branches of a last
  `if` with `else` and the arms of a last `case`; `return` stays for early
  exits.
- Guards: `return x if c`, `return if c`, `break if c` and `next if c`.
- One-line def: `def double(x: Int) -> Int = x * 2`.
- `std/option_parser`: `min_float` and `max_float` limit a `Float` option or
  argument.
- Native API 1.3: `an_blocking` runs a C library call that switches stacks out
  of the collector's way.

### Changed

- **Breaking:** `Process.spawn`, `Process.spawn_captured` and
  `Process.spawn_channel` take a `Process.Options` record (`timeout_ms`,
  `chdir`, `env`, `out`, `err`, `pgroup`) instead of positional arguments; `dir`
  is now `chdir`.
- `agentica fmt` drops the `return` of a function's last value, writes a lone
  `return`, `break` or `next` body as a guard and a one-`return` def as a
  one-line def, so `fmt --check` flags existing code until it is formatted.
- A function that ends with a value of the wrong type is now
  `CHECK-TYPE-MISMATCH` at that value, not `CHECK-MISSING-RETURN`.
- `std/option_parser`: a Float option or argument refuses a value that is not
  finite.
- `agentica test`: the time of a file's first test no longer counts the start
  of the file's child VM; a child that fails or takes over 30 seconds to start
  is a file error.
- The native API docs say which terms a dirty call can read back.

### Fixed

- `agentica fmt` keeps a comment after the last statement of an `if` or `elsif`
  body on its line; it moved up, or failed with `FMT-INTERNAL`.

## [0.28.0] - 2026-11-10

### Added

- `agentica test --coverage` writes the line coverage of the sources that the
  tests ran to `coverage/lcov.info` (LCOV) and prints a summary of each file.
- `std/analysis`: `Analysis.bodies(session, path)` gives the functions of a file
  with their bodies as a typed tree, for proof tools. It is experimental: its
  shape may change between releases without a breaking mark.
- `xs.index(value)` gives the position of the first item `==` the value, and
  `xs.find_index do |x| ... end` of the first that passes the block, as an
  `Optional[Int]`.
- `std/option_parser`: `OP.new(..., rest)` keeps the positional words after the
  arguments, which `OP.rest` returns (as Ruby's `parse` does) and
  `OP.after_dashes` splits at `--`.
- `Process.spawn(cmd, args, timeout_ms, env, out, err)` sends the child's
  stdout and stderr to files, with no shell and no 1 MiB limit.
- `JSON.decode(text, List[T])` and `JSON.decode(text, Map[String, T])` read a
  top-level JSON array or object of a decodable type in one call.
- `agentica lint` suggests a pipe for three calls nested in first position
  (`LINT-NESTED-CALL`).
- `optional = true` in `[native.NAME]` beside `build`: when the module cannot
  be built, the program runs without it after a warning.
- `HTTP.prepare(message)` frames a WebSocket message once, so a broadcast does
  not frame it for every socket.
- **Breaking:** `HTTP.Message` has a new variant, `Prepared(Bytes)`; a `case`
  on it with no `_` arm needs a `Prepared` arm.
- `pgroup: true`, the last parameter of `Process.spawn`, `spawn_captured` and
  `spawn_channel`, starts the child in its own process group, and stopping it
  while it runs stops the programs it started too (Linux and macOS).
- `agentica --coverage FILE` (and `agentica run --coverage FILE`) writes the
  line coverage of the run as LCOV.

### Changed

- `File.read_line` is much faster on a large file: a line already in the handle's
  buffer needs no I/O job.

### Fixed

- `JSON.decode`, `JSON.schema` and `T.codec` take a type alias of a struct or
  enum; they failed with `LOWER-UNSUPPORTED` or at run time.
- `Cache.memory` no longer leaks bytes, or moves back a generation, when a
  rotation is taken over after a 2 s stall or a cancel of the task running it.
  The lease now runs on the `clock` option, so a clock that stops keeps a
  rotation from being taken over.
- A header value with a Latin-1 character (`é`) is sent as its single byte and
  read back as the same text; it was accepted but made `std/http` answer an
  empty 500 or fail the request.
- A run that cannot start a scheduler thread (a low `ulimit -v` or
  `ulimit -u`) prints one line and exits with status 70; so does one that
  cannot start the I/O thread pool, on Linux and macOS. They used to abort.
- A child's stderr no longer stalls the event loop when the program's stderr is
  a full pipe that the VM writes with plain blocking writes (a descriptor it
  cannot reopen): the children wait for it instead.

## [0.27.0] - 2026-11-08

### Added

- `OpenSSL.RSA.public_encrypt_oaep(pem, data)` encrypts with an RSA public key
  in PEM and OAEP padding (SHA-1), as MySQL's `caching_sha2_password` needs.
- Builtin families: `Family.Member.fn(...)` calls a builtin of a family, and a
  member the family lacks is `CHECK-UNKNOWN-NAME` with the list of members.
- `AGENTICA_GC_HEAP` sets the size the collector's heap starts at (`32M` by
  default, `0` for libgc's own start).
- `outgoing_queue` of `HTTP.WebSocketOptions` sets how many messages a
  WebSocket's `outgoing` channel holds (default 8, as before).

### Changed

- **Breaking:** the hash of a package that has `.agc` files under `_build/` or a
  root `deps/` changes (lock it again), and such files are no longer shipped or
  importable (`CHECK-IMPORT-PATH`).
- **Breaking:** the crypto builtins are the `OpenSSL` family: `Digest`, `HMAC`,
  `Cipher`, `CMAC`, `KDF` and `SecureRandom` are `OpenSSL.Digest`,
  `OpenSSL.HMAC`, `OpenSSL.Cipher`, `OpenSSL.CMAC`, `OpenSSL.KDF` and
  `OpenSSL.Random`. An old name is `CHECK-UNKNOWN-NAME` with the new one in the
  help. `OpenSSL` is reserved; `Digest`, `Cipher`, `HMAC`, `KDF`, `CMAC`,
  `SecureRandom` and `Crypto` are free names.
- The collector's heap starts at 32 MB, so a busy program collects less often:
  faster, for up to about 32 MB more memory in a program that allocates a lot.
- A WebSocket of `std/http` writes the messages queued in `outgoing` in one
  socket write and has one task less per connection: fan-out to many sockets is
  several times faster, and a connection takes about 23% less memory. The pong
  of a ping goes out behind what the session queued, and a session that closes
  its own `outgoing` may get no pongs.
- With more than one scheduler, a plain TCP send that the kernel takes at once
  goes out from the task's own scheduler instead of the I/O thread, so HTTP
  responses skip a hop; WebSocket connections of `std/http` send as before.
- `String#slice` and `String#at` on non-ASCII text are faster: a slice to the
  end does not walk the text, and runs of ASCII are crossed 8 bytes at a time.
- On a Linux host where reading the clock is a system call (an HPET clock
  source), the event loop reads a cheaper clock, so a server makes fewer system
  calls per request; there an I/O timeout, or a `Task.sleep` at one scheduler,
  may end up to about two kernel ticks and 2 ms late.
  `Time.monotonic_ms` reads the exact clock again on other Linux hosts.
- **Breaking:** in a `Scenario Outline`, a `<name>` that is not a column of the
  `Examples` is no longer `PARSE-GHERKIN-PARAMETER` (the code is gone); it
  stays as written, as in Cucumber, so `#include <stdio.h>` in a Doc String
  works. A misspelled column is now an undefined step.
- **Breaking:** `Path.cwd` and `Path.resolve(".")` or `Path.resolve("x/..")`
  no longer end in `/` (except at a root); `Path.resolve` keeps a trailing `/`
  only when the path ends in one. Join with `Path.join`: code like
  `cwd + "data.txt"` or `cwd.slice(0, cwd.length - 1)` breaks.

### Removed

- The DuckDB FFI example (`examples/ffi/duckdb/`) and its provisioning tool: it
  moves to the `agentica-db` repository. `examples/ffi/demo.c` stays the FFI
  example that needs no download.

### Fixed

- An I/O timeout never ends before its time; it could end up to 1 ms early.
- `Task.sleep`, a channel timeout and a `Task.await` or `Task.map` timeout
  never end before their time; they could end up to 1 ms early.
- Parallel first runs of a `[native]` module build it once and all succeed;
  before, they could fail with `PKG-NATIVE-BUILD` ("File exists").
- `agentica test` no longer takes a `steps.agc` from above the working folder
  for a path below it; the search stops at the working folder, as documented.
- A big `_build/` no longer slows each start of a package with `[native]`: the
  package hash skips it, and `check`, `fmt`, `lint` and `test` on a folder
  skip `_build/` too.
- `Cache.bytes` of `std/cache` stays exact when a task stalls while the
  generations rotate; it could keep counting an entry that a removal dropped.
- `File.try_lock` works on a handle opened with `"append"` on Windows; it
  failed with "Operation not permitted".

## [0.26.2] - 2026-11-08

### Added

- `agentica.toml` accepts a `[tool.NAME]` table for other tools; Agentica reads
  nothing inside it.

## [0.26.1] - 2026-11-07

### Added

- A fetched package pinned in `agentica.lock` builds its native module when a
  file first uses it; `install` does not build it.
- `Analysis.native_modules` in `std/analysis` describes the `extern module`
  blocks of a file.

### Fixed

- A `resource` in an `extern module` whose library comes from a
  `[native.NAME]` table is no longer refused with `CHECK-NATIVE-TYPE`.

## [0.26.0] - 2026-11-07

### Added

- `extern module "NAME"` calls C written for Agentica, with Agentica types.
- A `compute def` of an `extern module` block runs on the compute pool.
- `resource Name` in an `extern module` block: a handle that the module frees.
- The profile has a `native` row per native module function.
- `[native.NAME] build = { sources = [...] }` in `agentica.toml` builds a
  native module from its C sources (`PKG-NATIVE-BUILD`); a run, `compile`,
  `test` or `install` runs your C compiler, `check` never builds, and neither
  does a fetched package. The release archives ship
  `include/agentica_native.h`.
- `Random.seed` gives the seed of the run, so `--seed` with it gives the same
  random numbers.

### Changed

- Under any `--deny-*` flag or `--sandbox` no native module is built: the run
  is `RUNTIME-NATIVE-DENIED`, and `compile` refuses it (`PKG-NATIVE-BUILD`).
- The version selector of the documentation site lists `dev` first, and on a
  phone it sits inside the menu.

## [0.25.1] - 2026-11-06

### Added

- `override = true` and `path = "../folder"` in a dependency of the root
  `agentica.toml`; packages cannot use either (`PKG-ROOT-ONLY`).
- `{pid}` in `AGENTICA_VM_TRACE_FILE` is replaced by the process id.
- `agentica test --timing` shows the time of the run, of each file and of the 5
  slowest scenarios; the `--json` report has `duration_ms`.

## [0.25.0] - 2026-11-06

### Added

- `User.codec` is the `Codec[User]` of a struct or enum, with `decode`,
  `encode`, `from` and `members`; generic code takes a `Codec[T]`.
- `Native.function?("NAME", "symbol")` tells whether a native library exports a
  function.
- `Native.mutex()` and `lock.synchronize do ... end` guard the calls of a native
  library that is not thread-safe.
- A `case` gives a value on the right side of an assignment, after `return` and
  as the last line of a block (`CHECK-CASE-ARM-VALUE`).

### Changed

- **Breaking:** `User.codec` replaces `JSON.codec(User)` and `Codec[T]` replaces
  `JSON.Codec[T]`; `Codec` is now reserved, as a type name and as an import
  alias.
- **Breaking:** a `case` on the last line of a block whose result type is not
  known, such as the block of `Task.spawn`, gives the block's value when no arm
  is `Void`: `Task[Int]` and not `Task[Void]`, and arms of two non-`Void` types
  are `CHECK-TYPE-MISMATCH`.
- **Breaking:** `def` calls of an `extern` block on different schedulers run at
  the same time, as `compute def` calls do; guard a library that is not
  thread-safe with a `Native.Mutex`.
- Native calls are faster: a call site's prepared call is kept per scheduler.
- `Time.monotonic_ms` is cheaper on Linux and may lag the exact time by up to
  one kernel tick (at most 10 ms).

### Fixed

- `Native.load` keeps a hold of its own on the library, so a concurrent
  `Native.function?` probe can no longer unload it.
- `Process.channel_read_line` and `Process.parent_read_line` give
  `error("process: line cut off")` for a last line with no line ending.
- `agentica lint` no longer hides a `+` chain or a single pipe that sits first
  in a chain of the other kind.
- A callback that C calls after its close gets zero instead of crashing, and a
  `compute def` whose C calls a closed handler callback fails with
  `RUNTIME-NATIVE-CALLBACK`.
- A cancelled task whose `compute def` call found no pool thread gives back its
  `Native.Mutex`.
- `agentica fmt` counts the trailing comma of a filled list
  (`CHECK-LINE-TOO-LONG`).

## [0.24.4] - 2026-11-06

### Added

- The documentation site has a version selector: one site per release and
  `/dev/`.
- `ATS[Bytes, V]`: a shared table takes `Bytes` keys, as a `Map` does.

## [0.24.3] - 2026-11-05

### Added

- `AGENTICA_PERF_MAP=1` writes `/tmp/perf-PID.map`, so Linux `perf` names the
  functions the JIT compiled.
- `Task.monitor(task, channel, wrap)` sends a `TaskDown` notice when a task
  ends; `Task.current` and `task.id` name the running task.
- `std/cache`: a `Cache.Store` contract for caches shared by tasks, and
  `Cache.memory`, a bounded cache with a byte budget, `max_entries` and a time
  to live.

### Changed

- Faster runs: the memory collector grows the heap sooner, for about 13% more
  peak memory on large heaps (`GC_FREE_SPACE_DIVISOR=3` keeps the old setting).
- Maps and Sets with Int keys are faster.

## [0.24.2] - 2026-11-05

### Changed

- Servers on several schedulers scale better: `compute def` calls skip the I/O
  thread, and fewer wakes and clock reads are spent between threads.

## [0.24.1] - 2026-11-05

### Added

- `agentica test --jobs N` runs up to `N` test files at the same time (default
  1); the report keeps the order of the files.

## [0.24.0] - 2026-11-05

### Added

- `agentica lint` suggests style changes with `LINT-` codes; it exits 0, and
  `--strict` exits 1 for CI.
- `std/bdd`: the steps `stdout includes:` and `stderr includes:`.
- `std/option_parser`: `min` and `max` on an `Int` option or argument.
- `s * n` repeats a String, as Ruby's `String#*`.
- A `==` refused because a struct field has no equality also marks that field.
- `JSON.encode`, `from`, `decode`, `schema` and `codec` take user enums
  (`{"tag": "Rect", "values": [...]}`); only non-generic ones decode.

### Changed

- **Breaking:** an unused import alias is an error (`CHECK-UNUSED-IMPORT`), and
  an alias without its member (`u: User`) is `CHECK-IMPORT-NAME`.
- **Breaking:** an unused variable, block parameter or pattern name is an error
  (`CHECK-UNUSED-VARIABLE`); name it `_` or `_name`. Function parameters are
  never reported.
- **Breaking:** a dropped `Result` is an error (`CHECK-UNUSED-RESULT`); write
  `try`, a `case` or `.unwrap!`, or `_ = f()` to drop it on purpose.
- **Breaking:** a statement after `return`, `break` or `next`, or after an `if`
  or `case` that always ends in one, is an error (`CHECK-UNREACHABLE-CODE`).
- **Breaking:** a `*_test.agc` file may have top-level `test_*` functions
  instead of `main`, but not both (`CHECK-TEST-MAIN`; also new:
  `CHECK-TEST-SIGNATURE`, `CHECK-TEST-NAME`).
- **Breaking:** `std/option_parser` help shows its notes in brackets
  (`[default: 8080]`) and choices as the value name (`--stats on|off`).
- **Breaking:** `xs.min_by` and `xs.max_by` give an `Optional`, not a `Result`
  (`ok?` becomes `some?`).

### Fixed

- A `Scenario Outline` keeps an unknown `<...>` that looks like HTML as written.
- `KDF.scrypt` and `KDF.pbkdf2_hmac_sha256` run on the compute pool, so other
  tasks keep running; a queued call of a cancelled task, or after `main` has
  returned, does not start.
- **Breaking:** a KDF call inside a native callback is
  `RUNTIME-NATIVE-CALLBACK`.
- Failed I/O calls inside a native callback no longer leak memory.
- A refused `Process.parent_send` from a native callback no longer corrupts the
  channel.
- On Windows, spawn `env` names that differ only in non-ASCII case are an error.
- `Native.close` of a resource that a running `compute def` call uses, directly
  or through the resource it came from, frees it when the call returns.
- A native callback closed while a fast native call still uses it stays callable
  until that call returns.

## [0.23.0] - 2026-11-03

### Added

- `std/option_parser` reads the command line into typed values, in the style of
  `argparse` with Ruby names (`Arg`, `Opt`, `OP.parse`, `--help`, `OP.run!`).
- `==` and `!=` compare structs, enums, lists, maps, sets and Results in depth.
- Number helpers with Ruby names: `n.abs`, `a.gcd(b)`, `n.pow(e)`, `x.floor`,
  `x.ceil`, `x.round` and `Math.sqrt(x)`.
- `n.clamp(min, max)` on Int and Float, and `xs.min` and `xs.max`, which give
  an `Optional` (`none` for an empty list).
- `xs.include?(x)` (also `member?`) tells whether a list holds a value.
- `agentica test` scenarios set the environment and arguments of the program
  under test, and `BDD.after` registers a cleanup that runs after each scenario.
- `Process.spawn`, `spawn_captured` and `spawn_channel` take an `env` map for
  the new program.
- `File.open(path, mode) do |f| ... end` closes the file when the block ends.
- A parameter or struct field default may name a module constant.
- An `Fn` struct field is called by its name: `store.put(a, b)`.

### Changed

- **Breaking:** `Math` is a builtin module name, so it can no longer be an
  import alias or a declaration name.
- Many runtime error texts now say what failed in plain words instead of Racket
  wording; code that matches on the old texts must be updated.
- A process or child channel timeout now says `process:`, not `network:`.
- `agentica fmt` puts a pipe chain of two or more `|>` one stage per line, and
  an empty line after a statement of several lines.
- `agentica fmt` keeps a method chain written with a `.` at the start of each
  line, with no parentheses.
- `agentica fmt` keeps a too-wide trailing comment on the last line of a
  statement of several lines, and adds no empty line before the comment that
  closes a block.

### Fixed

- `agentica fmt` no longer refuses a file with `FMT-INTERNAL` for a comment
  inside a pipe chain or after the `(` of a statement's value.

## [0.22.0] - 2026-11-02

### Added

- `std/utc` turns Unix milliseconds into the date and time in UTC and into RFC
  3339 text, as Ruby's `Time#utc.iso8601` does (`UTC.iso8601(Time.now_ms)`).
- `TCP.remote_address(socket)` returns the peer's IP address without the port
  (`"127.0.0.1"`, `"::1"`), for TCP and TLS sockets.
- `HTTP.serve` (and `serve_tls`) serves pages, streamed files, uploads and
  WebSockets on one port: its `HTTP.App` gets the body on a channel and returns
  an `HTTP.Answer`; `HTTP.app` wraps a plain `HTTP.Handler` and answers a body
  it cannot read 413, 431 or 400.
- `HTTP.body_refusal(message)` is the answer for a body that `HTTP.read_all`
  could not read (413, 431 or 400, closing), as `HTTP.app` gives it, for a
  route that reads the body itself.
- `std/http` servers give the handler the client's IP address in
  `request.remote_addr` (Rack's `REMOTE_ADDR`).
- EAG templates, Agentica's ERB: a heredoc `<<~EAG` with the tags `<%= %>`,
  `<% %>`, `<%# %>`, `<%%` and `-%>`, checked with the code around it and
  needing `import EAG from "std/eag"`; `EAG.html_escape` is Ruby's
  `ERB::Util.html_escape`. A heredoc named `EAG` is now a template, not plain
  text, and may have one line.
- An EAG template can name an escaper: `<%@ escape &F %>` on its first line,
  with `F` a `Fn[String, String]`, escapes every `<%= %>`; `<%== %>` stays raw.

### Changed

- `HttpServerOptions.max_body_bytes` may be up to 256 MiB, and `HTTP.serve`
  caps every request body with it (1 MiB by default): a larger
  `Content-Length` is answered 413 before the app runs, with no
  `100 Continue` first.

### Removed

- **Breaking:** `HTTP.listen`, `listen_stream`, `listen_upload`,
  `listen_websocket`, their `_tls` forms, `HTTP.upgrade_only` and the types
  `HTTP.StreamHandler`, `UploadHandler` and `UpgradeHandler`: `HTTP.serve`
  serves every kind of route, `HTTP.serve(host, port, HTTP.app(&handle),
  options)` for a handler (the network page has the table). A WebSocket
  handshake now reaches the app, where `listen`, `listen_stream` and
  `listen_upload` answered it 501.

### Fixed

- An `HTTP.serve` server that is closing no longer answers 400 to a valid
  request: a request with no body gets its answer, and one whose body the close
  cut short gets none.

## [0.21.0] - 2026-11-02

### Added

- `agentica help std/MODULE` lists the exports of a standard library module
  with their summaries, and `agentica help std/MODULE.NAME` prints one export
  with its signature and `##` doc (`--json` too).
- `std/regex`: regular expressions in linear time, with the RE2 syntax
  (`Regex.match`, `find_all`, `replace`, `split`), matched inside the VM.
- Regex literals `/pattern/flags` (flags `i` and `m`), checked when the
  program is compiled; the file imports `std/regex`.

### Changed

- Code under the JIT that unwraps Optionals (`unwrap!`) or builds Map literals
  runs faster: such functions now get machine code.
- Under the JIT, a loop that calls `map`, `filter`, `reduce`, `any?`, `all?`,
  `each`, `sort_by`, `times`, `upto` or `downto` runs their blocks from machine
  code, without a trip through the interpreter at each call.
- Under `--jit on`, a function without a loop that calls such block builtins
  now gets machine code when compiled code calls it.
- A disabled `Logger.debug` (or `info`, `warning`, `err`) call is cheaper,
  above all under the JIT.
- `CHECK-IMPORT-IO` for a relative import says that an import is relative to
  the importing file and names the path it tried; when the same path from the
  project folder has the file, the help gives the form to write (`"../src/lib"`).

### Fixed

- Compiling deeply nested `some(...)` or `ok(...)` calls or list literals, with
  or without a type annotation, takes time in proportion to the depth (900
  levels of `some`: from 0.13 s to 0.05 s).
- On macOS and Windows, the end of a run no longer hangs when a `compute def`
  call holds the lock of C `stdout` or `stderr` (blocked writing to a pipe
  nobody reads); that stream's buffered native output may be lost, as on Linux.

## [0.20.0] - 2026-11-01

### Added

- `HTTP.listen_websocket` (and `listen_websocket_tls`) upgrades a request to a
  WebSocket (RFC 6455): `HTTP.accept_websocket` checks the handshake and runs a
  session that gets `HTTP.Message`s (text, binary, ping, pong, close) on two
  channels, and `HTTP.upgrade_only` wraps an ordinary `Handler` for the other
  routes. Unmasking is slow (about 7 MB/s); the other `listen` forms still
  answer an `Upgrade` 501.
- `HTTP.listen_upload` (and `listen_upload_tls`) gives a handler the body of the
  request on a channel as it arrives (`HTTP.RequestBody`: `pieces` and a `done`
  task), for uploads too big to hold; `HTTP.read_all` collects a body for a
  small route.
- `HTTP.Handler`, `HTTP.StreamHandler` and `HTTP.UploadHandler` name the handler
  types of the `listen` forms; a middleware is a function from a `Handler` to a
  `Handler`.
- `HttpClientOptions(proxy: "http://host:port")` sends the client's `http://`
  requests through a forward proxy, and `https://` requests through a `CONNECT`
  tunnel with TLS to the target inside it.
- A proxy URL with user info logs in with `Proxy-Authorization: Basic` (proxy
  only); a `407` is an error that names the proxy, not the credentials.
- `HTTP.proxy_from_env(url)` returns the proxy that `http_proxy`, `https_proxy`
  and `no_proxy` name for a URL (curl's rules), or `""`.
- `TLS.client_context` and `TLS.server_context` build a `TlsContext` once from
  its PEM files, for `TLS.listen(host, port, context)` and
  `HttpClientOptions(tls: some(context))`, which many clients can share.
- `TLS.upgrade(socket, context, host, timeout_ms)` starts TLS on an open TCP
  socket (STARTTLS), as a client or a server by the context's role.
- `TlsClientOptions` and `TlsServerOptions` take `alpn: List[String]`, the
  protocols ALPN negotiates, and `TLS.alpn(socket)` returns the one selected;
  `std/http` halts on an `alpn` other than `[]` or `["http/1.1"]`.
- `agentica fmt [PATH...]` formats the files in place and `agentica fmt -`
  formats standard input; the `[style]` of the nearest `agentica.toml` sets the
  width and `blank_line_after_end`, and a wrong call is `FMT-USAGE` (exit 2).
- `agentica fmt --check [PATH...]` lists the `.agc` files whose layout the
  formatter would change and exits 1 if there are any; `agentica fmt --tree
  FILE` prints the tree that formatting keeps.
- `File.replace(path, data)` replaces an existing file in one step, keeping its
  permission bits and any symbolic link to it.
- `channel.empty?` is `true` when no value is left to receive.
- The JIT runs on Linux ARM64 and macOS arm64 too, on by default as on x86-64
  (`--jit off` turns it off).

### Changed

- **Breaking:** `TLS.connect`, `TLS.listen`, the `HTTP.listen_*_tls` forms and
  `HttpClientOptions` (`tls` replaces `ca_file`) take a `TlsContext` in place
  of PEM paths. The network page's "Moving to contexts" lists each old form
  and its new one.
- **Breaking:** `HttpClientOptions` holds a `TlsContext` (`tls`), so
  `JSON.schema`, `JSON.decode` and `JSON.encode` refuse it. `TlsClientOptions`,
  `TlsContext` and `TlsServerOptions` are reserved type names.
- **Breaking:** `channel.closed?` is `true` as soon as the channel is closed,
  even with values still buffered (as Ruby's `Queue#closed?`), so a producer
  sees the reader's close between sends. Write `ch.closed? and ch.empty?` for
  the old meaning, closed and drained.
- **Breaking:** `agentica check` reports a line longer than `[style]
  max_line_width` as `CHECK-LINE-TOO-LONG`. Heredoc bodies and long strings
  count too, and `fmt` cannot break them: split them by hand.

## [0.19.0] - 2026-10-31

The first stable release since 0.18.0, with the changes of `0.19.0-beta.1`,
`0.19.0-beta.2` and `0.19.0-beta.3` below.

### Added

- `bytes.decode(encoding)` and `text.encode(encoding)` read and write UTF-8,
  UTF-16, UTF-32 (LE, BE, or with a byte order mark), ASCII, Latin-1,
  ISO-8859-15 and Windows-1252.
- Hex, binary and octal integer literals, as in Ruby: `0xFF`, `0b1010`,
  `0o755`, with `_` between digits.
- `HTTP.start`, `HTTP.send_request`, `HTTP.read_body` and `HTTP.finish` give
  one HTTP/1.1 connection that the program drives: read the response head,
  then the body piece by piece, and send a second request on the same socket
  once the body has been read to its end (after Ruby's `Net::HTTP`).
- `HTTP.get_response(url)` and `HTTP.post_response(url, body)` make one
  request with no client to open or close, as Ruby's `Net::HTTP.get_response`
  does. Many requests still use `HTTP.client()` with `get` and `post`.
- `HTTP.open` gives a response body on a channel (`HTTP.Stream`: `status`,
  `headers`, `body` and a `done` task) for a download too big to hold or that
  never ends, and `HTTP.upload` sends a body that another task feeds through a
  channel, chunked or with an exact `length`.

### Changed

- `HTTP.text` decodes the `charset` of `Content-Type` with `bytes.decode`: a
  Latin-1, Windows-1252 or UTF-16 body that was an error now decodes, and a
  `us-ascii` body with a non-ASCII byte is now an error.

## [0.19.0-beta.3] - 2026-10-31

### Added

- `HTTP.StreamResponse` takes `length: some(n)`: a streamed body of known
  size goes out with `Content-Length` and no chunk framing, and a body that
  ends short or runs over closes the connection.
- Every field of `HttpClientOptions` and `HttpServerOptions` has a default,
  so `HttpClientOptions(timeout_ms: 5000)` changes one field.
- `HTTP.client`, `HTTP.listen` (and its TLS and stream forms), `HTTP.download`
  and `Archive.extract_tar` / `extract_zip` take their options last with a
  default, so `HTTP.client()` and `HTTP.listen(host, port, &handle)` work.
- `JSON.encode` and `JSON.from` work on a value of a type parameter inside a
  generic function; each call checks that the type it binds is encodable
  (`CHECK-NOT-ENCODABLE` at that argument).

### Changed

- `"text".bytes` on a string literal without interpolation is a constant made
  once when the program loads, not a copy on each evaluation.

### Removed

- **Breaking:** `HTTP.client_options()`, `HTTP.server_options()`,
  `HTTP.download_options()` and `Archive.options()`: leave the argument out, or
  build the record (`HttpClientOptions(timeout_ms: 5000)`,
  `HttpServerOptions()`, `HTTP.DownloadOptions()`, `Archive.Options()`).

### Fixed

- A native callback may print more than the output buffer holds; it waits for
  the writer instead of failing with `RUNTIME-NATIVE-CALLBACK`.

## [0.19.0-beta.2] - 2026-10-31

### Added

- `callback Name(params) -> result` in an extern block and
  `Native.callback(Name, &fn)`: C calls an Agentica function back (`qsort`, a
  SQLite collation); `Optional[Name]` parameters pass NULL for `none`.
- A parameter may default to a struct built with no arguments, `options:
  Options = Options()`, when every field of the struct has a default.
- `HTTP.text(body, headers)` decodes a body as UTF-8 only: the `charset` of
  `Content-Type` must be `utf-8` or absent, and any other charset is an error
  that names it.

### Changed

- A parameter whose type has a type parameter may take a default (`none`, `[]`
  or `{}`), as a field of a generic struct does.
- **Breaking:** the body of an `HttpResponse` is `Bytes`, for the client's
  responses and for the ones a `listen` handler returns (write `"text".bytes`,
  and `HTTP.text(r.body, r.headers)` to read text); `HttpResponse` is no longer
  JSON encodable. `HTTP.post` and `HTTP.request` take a `Bytes` body before
  `headers`, which is `[]` by default and no longer comes first. Rebuild `.agcb`
  files that call them.
- **Breaking:** the `body` of an `HttpRequest` in a `listen` handler is `Bytes`,
  as the client sent it (read text with `HTTP.text(request.body,
  request.headers)`); the server no longer answers 400 for a request body that
  is not UTF-8. Rebuild `.agcb` files with such a handler.

### Fixed

- Compiling deeply nested `some(...)` calls is much faster (900 levels: from
  4 s to 0.6 s).

## [0.19.0-beta.1] - 2026-10-30

### Added

- Linux ARM64 builds and CI, with native calls; the JIT stays x86-64 only.
- A `linux-arm64` release archive (glibc 2.28), which runs on the interpreter:
  no JIT on ARM64 yet.
- `HTTP.listen_stream` and `HTTP.listen_stream_tls`: a handler returns an
  `HTTP.StreamResponse` whose body is a `Channel[Bytes]`, sent as chunks as they
  arrive, for Server-Sent Events, tokens or files; `HTTP.whole(data)` is the
  channel of a route with one whole body.

## [0.18.0] - 2026-10-30

### Added

- `agentica check [PATH...]` checks several files and folders and prints a
  count; `--json` gives one entry per file.
- `TLS.connect` takes an optional client certificate and key for mTLS.
- `Cipher.des_ede3_cbc_encrypt` and `_decrypt`, and `CMAC.aes` and
  `CMAC.des_ede3`.
- `Cipher.aes_256_gcm_encrypt` and `_decrypt`.
- `KDF.pbkdf2_hmac_sha256` and `KDF.scrypt`.
- `Optional[T]` for a value that may be missing: `some(x)`, `none`, `case`
  arms, `==`, and the methods `unwrap_or`, `unwrap!`, `map`, `some?`, `none?`
  and `to_result`.
- JSON encodes and decodes `Optional[T]`, and `none` may be a field or
  parameter default.

### Changed

- **Breaking:** rebuild `.agcb` files compiled by 0.17.x that call
  `TLS.connect`.
- **Breaking:** `Cipher`, `CMAC` and `KDF` are reserved type names.
- **Breaking:** `File.stat` and `File.lstat` give `kind` `"fifo"`, `"socket"`,
  `"characterSpecial"`, `"blockSpecial"` or `"unknown"` instead of `"file"`
  for special files.
- **Breaking:** `Optional`, `some` and `none` are reserved names; rebuild
  `.agcb` files compiled by 0.17.x that declare their own `enum Optional`.
- **Breaking:** `map.get(key)` and `text.index_of(part)` give an `Optional`
  instead of a `Result` (use `.to_result("message")` for `try`); rebuild
  `.agcb` files compiled by 0.17.x that call them.

## [0.17.0] - 2026-10-30

### Added

- `Bytes`, a compact immutable byte string: `s.bytes`, `Bytes.from_list`,
  `b.to_a`, `b[i]`, `slice`, `take`, `drop`, `+`, `Bytes.concat`, `==`, and use
  as a `Map` key or `Set` item.

### Changed

- **Breaking:** `Bytes` is a reserved type name. A struct, enum, type alias or
  import alias called `Bytes` is `CHECK-REDEFINED-NAME`.
- **Breaking:** `Digest`, `HMAC`, `Base64` and `SecureRandom.random_bytes` take
  and return `Bytes` instead of `List[Int]`.
- **Breaking:** `IO.read_bytes`, `File.read_bytes`, `File.write_bytes`,
  `File.sha256` and `String.from_bytes` use `Bytes`; `String.to_bytes` is now
  `s.bytes`.
- **Breaking:** `Zlib`, `File.chunks` and the Lazy byte steps (`gzip`,
  `gunzip`, `deflate`, `inflate`, `write_bytes`) use `Bytes`.
- **Breaking:** `TCP.recv_bytes`, `TCP.send_bytes`, `Process.read_bytes` and
  `Process.send_bytes` use `Bytes`.
- **Breaking:** `std/binary` reads from and writes `Bytes`; `Binary.concat` is
  replaced by `Bytes.concat`.
- **Breaking:** `C.Bytes` parameters take `Bytes`; `Native.get_bytes` returns
  and `Native.put_bytes` takes `Bytes`.
- **Breaking:** rebuild `.agcb` files compiled by 0.16.x: the byte builtin keys
  they import are gone.

### Fixed

- The JIT no longer overwrites the first argument register of a function value
  call with its result, which made a hand-made `.agcb` fail where the
  interpreter ran it.

## [0.16.0] - 2026-10-29

### Added

- `std/uri` encodes and decodes URL components and query strings.
- `std/html` escapes and unescapes HTML text.
- `std/cookie` reads a `Cookie` header and writes a `Set-Cookie` header.
- `std/mime` gives the media type of a file by its extension.
- `HMAC.secure_compare(a, b)` compares two byte lists in constant time.
- `Archive.Options()` and `HTTP.DownloadOptions()` give the default options.

### Changed

- `HTTP.request` and `HTTP.post` default `headers` to `[]` and `body` to `""`.
- `timeout_ms` defaults to 30000 on every `File`, `Dir` and `Path` call that
  takes one, and on `Process.spawn`, `spawn_captured` and `spawn_channel`.
- `File.open` defaults `mode` to `"read"`, `File.each_line` and `File.foreach`
  default `buffer_bytes` to 65536, and `spawn_captured` and `spawn_channel`
  default `dir` to `"."`.

## [0.15.0] - 2026-10-29

### Added

- `Base64` encodes and decodes bytes: `encode64`, `strict_encode64`,
  `urlsafe_encode64` and their decoders.
- `Digest.hexencode` and `hexdecode` turn bytes into hex text and back.
- `Digest.md5`, `sha1`, `sha256` and `sha512`, each with a `_hexdigest` form.
- `HMAC.sha256` and `HMAC.sha512`, each with a `_hexdigest` form.
- `SecureRandom.random_bytes`, `hex` and `uuid` draw secure random bytes for
  keys and tokens.
- `JSON.codec(User)` gives a `JSON.Codec[User]` with `decode`, `encode` and
  `from`, so generic code can read and write JSON of its type parameter.

### Changed

- **Breaking:** `Base64`, `Digest`, `HMAC` and `SecureRandom` are reserved
  names.
- **Breaking:** `Crypto.sha256` is now `Digest.sha256`; rebuild old `.agcb`
  files.
- `--jit on` is the default on x86-64; `--jit off` or `AGENTICA_JIT=off` turns
  the JIT off.
- `--jit on` keeps short loops that wait on channels, tasks, processes,
  sockets, stdin or files interpreted, and starts faster.

## [0.14.0] - 2026-10-28

### Added

- Generic structs: `struct Box[T]`, with the type argument inferred.
- Generic functions: `def first_or[T](xs: List[T], fallback: T) -> T`.
- `Analysis.entry` and `Analysis.adopt` share a file's analysis cache between
  tasks.
- `JsonField` can be a type argument of a generic struct for `JSON.encode` and
  `JSON.from`.

### Changed

- The experimental x86-64 JIT runs function values, tail calls, repeated block
  calls and small builtins inside compiled code.

### Fixed

- `JSON.encode` and `JSON.from` refuse a `JsonField[Nil]` behind a recursive
  generic field.
- Checking `JSON.encode`, `puts` or `to_s` of structs that refer to one another
  is no longer exponential.

## [0.13.0] - 2026-10-27

### Added

- `ATS[K, V]` shared tables that tasks update together, for counters and
  caches.
- `Type.members` lists the fields of a struct type as `List[StructMember]`.
- `JsonField[T]` fields tell an absent key, `null` and a value apart in JSON.
- `JSON.decode(json, T)` decodes a `Json` value directly.

### Changed

- **Breaking:** `ATS`, `StructMember` and `JsonField` are reserved names.
- **Breaking:** `JSON.schema` leaves out `required` when no field is required.
- The experimental x86-64 JIT compiles tail calls and struct updates.
- `--jit on` has a per-run compile budget; past it, code is interpreted.

### Fixed

- Windows: the check and bytecode caches retry removing a temporary file.

## [0.12.0] - 2026-10-27

### Added

- `resource Name, free_ref: c_function` for a resource freed by `void f(T **)`,
  such as `duckdb_close`.
- `Native.from_string(text)` and `text.bytesize` pass text with its byte length
  to C, and keep pointers into it.
- `Native.load("NAME")` opens a native library and returns a `Result`;
  `Native.closed?(x)` tells a closed resource or a freed buffer.
- `Native.offset(p, n)` and `Native.address(p)` point into an owned buffer and
  give a pointer's integer value.
- `Native.size_of`, `Native.get_struct` and `Native.put_struct` read and write
  a C struct of an extern block.
- Extern types `C.Int8`, `C.Int16`, `C.UInt8`, `C.UInt16`, `C.UInt32` and
  `C.Long`.
- `[native]` entries of `agentica.toml` may give `system` as an absolute path
  or a list of candidates.
- Float literals take an exponent: `1.0e300`, `1.5e-3`, `1e5`.
- Builtins can have default arguments, and `agentica help` shows them.
- `File.chunks(path)` reads a file as a `Lazy` of byte chunks, and
  `lazy.write_bytes(path)` writes them to a file.
- Lazy zlib steps `deflate`, `inflate`, `gzip` and `gunzip` work on byte
  chunks with bounded memory.
- `Zlib.deflate`, `inflate`, `gzip` and `gunzip` take default `level` (6) and
  `max_bytes` (1048576).

### Changed

- **Breaking:** the Zlib streaming encoder and decoder (`deflate_init`,
  `inflate_init` and the rest) and the types `ZlibEncoder`, `ZlibDecoder` and
  `ZlibProgress` are removed: use the Lazy steps.
- **Breaking:** `Zlib.deflate_file`, `inflate_file`, `gzip_file` and
  `gunzip_file` are removed: use `File.chunks(src).gzip.write_bytes(dst)`,
  which overwrites an existing `dst`.
- **Breaking:** the Zlib errors name `max_bytes` instead of `max_out_bytes`.
- An integer argument or struct field of an extern function takes the bits of
  its type, signed or unsigned: a `C.Int32` takes up to 2^32 - 1.
- The experimental x86-64 JIT (`--jit on`) runs more code compiled: native
  calls, small functions, String, List, Map and Set builtins, map reads, list
  literals, blocks with `map`, `filter` and `reduce`, module constants,
  structs, enum values and `try`.
- `--jit on` starts faster on large programs, uses less memory, and no longer
  slows down a program that compiles nothing hot.
- A warm `agentica check` and `agentica type-at` do less work (2.3 times faster
  on `compiler/`).
- The end of the run frees the native resources and buffers still open, so a C
  stream that `main` never closed keeps what was written to it; a running
  compute call that holds a resource delays the exit, at most the flush limit.

### Fixed

- `agentica doc`, `outline`, `type-at` and `refs` handle the re-exports of a
  facade file (`Web.Address`).
- A block of unknown result type (`map`, `Native.memory_pointer`, `Task.map`)
  that returns `error(...)` before its `ok(...)` no longer needs an annotation.

## [0.11.0] - 2026-10-26

### Added

- `export Alias.name` re-exports an imported name, so one facade module can
  hold the API of a package of several files.
- `[style] blank_line_after_end = true` in `agentica.toml` requires an empty
  line after a bare `end` (`CHECK-BLANK-LINE-AFTER-END`).
- `Task.spawn(&f)` and `Task.spawn do ... end` take a function or block with
  no argument.
- `agentica test --tags EXPR` keeps the scenarios whose tags match.
- `BDD.keep` and `BDD.call` keep a non-JSON value, such as an open
  connection, between the steps of a scenario; `BDD.read_line` gives a step
  the program's next output line.
- **Breaking:** `BDD.skip(ctx, reason)` ends a scenario as skipped; the text
  summary has `S skipped`, and `--json` has `skipped`, `reason` and the status
  `"skipped"`.

### Changed

- **Breaking:** `agentica test` without `--steps` uses the nearest
  `steps.agc` of each path that holds a feature; two different ones are a
  usage error.
- `Task.spawn_owning` takes a struct, enum, List, Map or Result that holds
  handles and hands them all over, or none.
- `check` and `type-at` keep checked imports in `_build/check/`, so a warm run
  is about 5 times faster; `--no-cache` turns it off.
- `Map.delete` and `Set.delete` are much faster on large maps, and
  `put`/`add` are about 2.5 times faster.
- A timed channel `send` or `recv` answered within a turn no longer reads the
  clock.

### Fixed

- Bytes written to a file are no longer lost at exit when its `File.close`
  or `File.write` times out.
- `agentica test` reports a failed step at its keyword's column, and names
  each `Scenario Outline` row `Name (values)`.
- `Given the Agentica program` no longer stops a program after 1,000,000
  steps.
- `resource Name, free: PQfinish` accepts a C free function that starts with
  a capital letter.
- Linux shutdown skips a standard C stream already locked by native compute
  code.
- `String#to_f` reads exponents and `+inf.0`, `-inf.0`, `+nan.0`.

## [0.10.0] - 2026-10-25

### Added

- Packages can download pinned native libraries from TAR or ZIP archives;
  `std/archive` safely extracts allowlisted TAR, gzip TAR and ZIP files.
- Experimental, opt-in `--jit on` / `AGENTICA_JIT=on` compiles supported hot
  loops to x86-64 machine code; compiled calls and returns transition through
  the interpreter. ARM remains interpreter-only.
- `HTTP.download` streams response bodies to files, with a 256 MiB limit.
- Module aliases read exported constants, and enum variants support bare
  method and field access.
- Struct fields can have defaults.
- Packages can declare native libraries for `extern` blocks
  (`PKG-NATIVE-PLATFORM`, `PKG-NATIVE-MISSING`).
- `extern` supports variadic functions, `C.Float`, `C.Function`, C structs by
  value, owned buffers and typed memory operations.
- `File.sha256` hashes regular files in fixed-size chunks; `Zlib` adds DEFLATE,
  gzip and CRC32 support for bytes, files and streams.
- Added FFI and DuckDB examples.

### Changed

- **Breaking:** `Native.string_at` and `Native.bytes_at` are replaced by
  `Native.get_string` and `Native.get_bytes`, which take an offset.
- `extern` blocks declaring a resource or struct are placed with their types
  and definitions.
- **Breaking:** top-level package `native/` files affect package hashes, as
  does `agentica.toml` when it declares native libraries or `native/` has
  non-`.agc` files; update affected locks with `agentica update`.
- Linux uses system zlib by default; `AGENTICA_ZLIB=vendored` selects the
  pinned static library.

### Fixed

- `Archive.extract_tar` correctly accepts destinations containing host
  backslashes, including Windows cache roots.

## [0.10.0-beta.1] - 2026-10-24

### Changed

- `Analysis.refresh` no longer checks again the modules that did not change,
  so an editor waits only for the edited file and the modules that import it.
- Loops and function calls run faster: the VM joins each step check, and each
  constant before an integer operator or compare, with the instruction after it
  (integer loops take about half the time they did in 0.9.0).

### Fixed

- A program with one busy task no longer runs about twice as slow with the
  default scheduler count: its own scheduler keeps it, and the idle ones stay
  asleep.

## [0.9.0] - 2026-10-23

The first stable release since 0.8.1, with the changes of `0.9.0-beta.1` and
`0.9.0-beta.2` below. Windows and macOS now run every feature that Linux runs.

### Added

- Windows: `Native.wait_readable` and `Native.wait_writable` wait on a native
  library's socket; any other value is an error.
- The `AGENTICA_VM_TRACE=profile` report ends with what the VM ran: an `op` row
  for each opcode with its share, the 20 most common opcode pairs, and an
  `events` line (frame reloads and the paths of builtin calls).

### Changed

- **Breaking:** the extern type `C.Int` is now `C.Int32`, so both widths are
  explicit (`C.Int32`, `C.Int64`); `C.Int` is `PARSE-EXTERN-TYPE`.

### Fixed

- On Windows a program no longer hangs at its end while a `compute def` call
  still runs and holds the lock of a C stream other than stdout or stderr.
- On Windows, `File.open(path, "create_private")` no longer follows a dangling
  link.

## [0.9.0-beta.2] - 2026-10-22

### Added

- `extern` blocks and `Native.wait_*` work on macOS (x86_64 and arm64).
- `Native.string_at`, `Native.bytes_at` and `Native.pointer` read memory that C
  returns and make sentinel pointers.

### Fixed

- Windows: `install`, `add` and `update` no longer leave temporary git folders
  in the package cache.
- Windows: a program with several schedulers no longer hangs, now and then, in
  a garbage collection.

## [0.9.0-beta.1] - 2026-10-22

Not published: the release smoke test failed, so `0.9.0-beta.2` is the first
release with these changes.

### Added

- `extern` blocks call C functions of native libraries on Linux x86_64 and
  Windows x64; `--deny-native` refuses such a program.
- Native types `C.Int`, `C.Int64`, `C.Double`, `C.Bool`, `C.String`,
  `C.Pointer`, `C.Bytes`, and `resource Name, free: fn` freed once.
- `out` parameters of extern functions return a record with `result` and one
  field per out value.
- `compute def` runs a long native call on the compute pool while other tasks
  run.
- `Native.wait_readable` and `Native.wait_writable` park a task on a native
  descriptor (Linux only for now).
- `length` and `size` work on `Map`, `Set` and `Range`.
- Ruby synonyms `collect`, `select`, `inject`, `detect`, `member?` and `key?`.
- `List.first`, `List.last`, and `empty?` on `List`, `Map` and `String`.
- `--deny-run` (which also denies native calls), `--deny-net`, `--deny-fs`,
  `--deny-env` and `--sandbox`, also for `agentica test`.
- `agentica install` fetches the packages of `agentica.lock` into `deps/`;
  `add` and `update` edit `agentica.toml` and the lock. **Breaking:** scripts
  named `install`, `add` or `update` run as `agentica ./NAME`.
- Builds read packages only from `deps/<name>/`; `agc_libs/` stays for local
  libraries.
- Git dependencies take `subdir` (`agentica add ... --subdir DIR`), so one
  repository can hold several packages.
- Workspaces: a `[workspace]` table lets members of one repository use each
  other's folders directly.
- Compiled programs are cached in `_build/bytecode/` (`AGENTICA_BUILD_DIR`
  moves it); `--no-cache` turns it off.
- `agentica help NAME` maps Ruby, Python and JS names to the builtin, and
  unknown methods suggest the Ruby one.

### Changed

- `help` and diagnostics show the Ruby form of a builtin (`s.strip`); both
  names still work.
- Windows: `agentica.exe` is long-path aware, so paths of 260 characters or
  more work when `LongPathsEnabled` is set.

### Removed

- **Breaking:** `--allow-run` is gone: programs may start processes by
  default.

### Fixed

- On Windows, open TCP and TLS sockets are closed, not reset, at the end of a
  run.
- Windows: non-ASCII text typed on a console reaches standard input as UTF-8.

## [0.8.1] - 2026-10-22

### Added

- `agentica type-at` (and `std/analysis`) answers a type name in an annotation,
  a type argument, a field or a payload (`kind` `type`), with the struct, enum
  or alias as definition.
- `std/analysis` has `type_at_partial` and `refs_partial`, as `type-at` and
  `refs` with `--partial`.

## [0.8.0] - 2026-10-21

### Added

- `agentica symbol NAME [PATH...]` finds where a name is defined, with its
  signature, `##` doc and span.
- `agentica refs NAME|FILE:LINE:COL [PATH...]` lists every reference to a name
  or to the name at a position.
- `agentica type-at` gives the `doc` and `signature` of a definition, answers a
  builtin with its `help`, and answers a local (parameter, binding, `for`
  variable, `case` pattern name).
- `type-at` and `refs` take `--partial`: a program in which some functions do
  not check is still answered.
- `Std.source(path)` gives the text of a `std/` source that the binary carries.
- `std/analysis` answers `check`, `outline`, `type-at`, `symbol` and `refs` from
  a program, over a session with unsaved buffers.
- `Analysis.refresh(session, path)` keeps the checked program in the session,
  so the next questions skip parsing and checking when nothing changed.

### Changed

- `std/internal/` can be imported only from `std/` modules
  (`CHECK-IMPORT-IO`).
- `agentica check` no longer requires `main`, so a library file checks clean;
  `run` and `compile` still report a missing `main`.
- **Breaking:** `Std` is a reserved type name.

## [0.7.0] - 2026-10-21

### Added

- `agentica doc PATH [--json]` prints the exported API of a file or a `std/`
  module with its `##` docs.
- `agentica outline FILE [--json] [--stdin FILE]` lists the declarations of a
  file, private ones too, with their signatures, docs and spans.
- `agentica type-at FILE:LINE:COL [--json]` gives the type and the definition at
  a position of a checked file; `type-at --stdin FILE:LINE:COL` reads the file
  from standard input.

### Changed

- **Breaking:** programs run on one scheduler per logical core by default, so
  tasks run in parallel and their order is not fixed; use `--schedulers 1` (or
  `AGENTICA_SCHEDULERS=1`) for the old order. `--max-steps` can trip a little
  late with more than one scheduler. `agentica test` refuses `--schedulers`;
  the VMs it starts read `AGENTICA_SCHEDULERS`.
- `HTTP.wait` returns only after the server's handlers and the tasks they
  spawned have ended; it used to return as soon as the server was closed.

### Fixed

- `agentica check --stdin --json` is a usage error (exit 2); it used to take
  `--json` as the file name.
- A child's stderr no longer stalls the VM when the VM's stderr is not read,
  and it keeps its order with stdout when both go to one pipe (`2>&1`).
- A Unix socket as standard output no longer holds the end of the run when its
  reader reads only after the exit and the output fills more than a quarter of
  its buffer.

## [0.6.0] - 2026-10-21

### Added

- `agentica check --stdin FILE` checks standard input as if `FILE` held it.
- `JSON.kind(value)` gives the kind of a JSON value as a String.
- `agentica help --json` with no NAME prints every builtin as a JSON array.

### Changed

- **Breaking:** extra words after `agentica check FILE` are a usage error
  (exit 2); they used to be ignored.
- `agentica --json help` prints the JSON array, not the text summary.

## [0.5.0] - 2026-10-21

### Added

- Packages: git dependencies in `agentica.toml`, pinned by `agentica.lock`, and
  imports as `pkg/<name>/<module>` from a cache filled by hand (no fetching
  yet). New codes `PKG-*` and `CHECK-IMPORT-PACKAGE`.
- `String.to_bytes(s)`, the UTF-8 bytes of a String.
- `Crypto.sha256(data)`, the SHA-256 digest of a list of bytes.
- Generic type aliases: `type Matrix[T] = List[List[T]]`.
- `Lazy[T]` pipelines over lists, ranges, `Lazy.produce`, file lines
  (`File.foreach`) and channels (`ch.lazy`), with `try` in every step block
  and `lz.write_lines(path, timeout_ms)`.
- `Task.cancel(task)` cancels a task and its descendants.
- A line that starts with `.name` continues the line before it.
- `Profile.measure`, `Profile.steps()` and folded flame graph stacks.
- TLS sockets and `std/http` on Windows; Windows trust reads the CA store for
  intermediates.
- One CI conformance matrix on Linux, Windows and macOS (Intel and ARM).

### Changed

- **Breaking:** with an `agentica.toml` in the folder of the root file or above
  it (up to the file system root), `pkg/` searches `agc_libs/` beside that
  manifest, and the manifest must be valid (`PKG-MANIFEST-INVALID`).
- **Breaking:** `Lazy`, `Profile` and `Crypto` are reserved type names.
- The lingering close of `std/http` drops at most 256 KiB of input.

### Fixed

- A cancelled `TCP.accept` or socket read gives up its place at once, and a
  task spawned by a cancelled task starts cancelled.
- A type alias sees only its own parameters.
- Windows: `pkg/` roots follow the documented rules.
- Windows: a standard input read no longer holds a pool thread.
- Windows: a socket as standard output or error keeps its unread output at
  exit.

## [0.5.0-beta.1] - 2026-10-20

### Added

- Native release archives for Linux x86-64, Windows x86-64, macOS Intel and
  macOS Apple silicon, with `SHA256SUMS`.
- `TCP` on Windows and macOS, and `agentica test` on Windows.
- `System.os()`.
- `--schedulers N` (`AGENTICA_SCHEDULERS`): the first step of the multicore VM,
  which still runs one scheduler outside a test switch.
- Windows test tooling: `make tests KIND=...`, Docker and Wine checks, and
  native console and Ctrl+Break checks in CI.

### Changed

- **Breaking:** `_` is a discard wherever a name is bound; reading `_` is
  `CHECK-UNKNOWN-NAME`.
- **Breaking:** on Windows, `Process.spawn_channel` gives the child one pipe per
  direction (`AGENTICA_CHANNEL=3,4`).
- TLS system trust uses the macOS and Windows stores, read once per process on
  every system.
- The HTTP client is written in `std/http` over `TCP` and `TLS`, and shares one
  TLS context per client.
- HTTPS servers time the TLS handshake as part of the wait for a request.
- Windows: `Path.remove`, `Path.rename`, `File.try_lock` and non-blocking
  standard input and output.
- A deadline and a result in the same loop pass resolve in the order the loop
  saw them.

### Fixed

- Windows runs `.com` programs and refuses ambiguous executable names.
- A socket as standard output no longer stalls tasks on macOS.
- Early UTF-8 errors in HTTP request bodies, closing of a cancelled
  `TCP.accept`, and Windows file errors, locks and `Process.close`.

## [0.4.1-beta.1] - 2026-10-17

### Added

- Native Windows files, imports, environment, driver and compiler bootstrap.
- Native compiler bootstrap and copied-binary checks on Windows and macOS.

- Type aliases, default parameter values, heredocs, case guards and nested
  patterns.
- Enumerable methods for lists and maps, plus `String.compare`.
- `Task.map` with bounded concurrency and per-item timeouts.
- VM profiling and a security reporting policy.

### Changed

- Faster compilation, program startup and test execution, with fewer
  allocations.
- Simplified compiler internals and shared VM operations for a future JIT.
- CI runs on GitHub-hosted Linux, macOS and Windows runners.
- Updated documentation and contributor guidelines.

### Fixed

- Windows and macOS VM builds and Linux CI toolchain compatibility.
- macOS FIFO completion after a reader closes.
- Native Windows file I/O, environment access and Unicode path handling.
- BDD runner selection in bootstrap and replacement front ends.

### Removed

- **Breaking:** logger `_meta` functions; use the level functions with optional
  fields instead.
- The legacy Racket compiler and its development tools.

## [0.4.0] - 2026-10-16

### Added

- One Linux binary with the compiler, VM and standard library included.
- CLI and test driver written in Agentica, plus `agentica run` for bytecode.
- Bootstrap builds without Racket and checks that the compiler reproduces
  itself.

### Changed

- **Breaking:** `agentica-vm` is replaced by `agentica run`; `AGENTICA_VM` is
  removed.
- **Breaking:** use `make` to build the single binary; the old build targets and
  separate executables are removed.

## [0.3.0] - 2026-10-15

### Added

- Module constants, named imports, immutable sets and struct updates.
- TOML, binary data and structured logging libraries.
- Task await timeouts and channel ownership.
- Private files and directories, file locks, safe removal and atomic renames.
- Environment and canonical path access, bit operations and nanosecond timing.
- Runtime and test stack traces, with better diagnostic suggestions.

### Changed

- Faster list operations; numeric lists use half the memory.
- More file metadata and portable source paths in bytecode.
- **Breaking:** imports use `import Alias from "path"`; source files must
  contain valid UTF-8.
- **Breaking:** declarations follow a fixed order; parser and checker nesting is
  limited to 1,000 levels.
- **Breaking:** bytecode formats 4 and 5 require recompiling older programs; new
  builtin type names are reserved and structs cannot have a function field named
  `with`.
- **Breaking:** the test driver runs in Agentica, with changes to infrastructure
  errors and temporary-directory cleanup.
- **Breaking:** child processes no longer inherit VM metrics variables.

### Fixed

- Generic enum type-checker crashes and misleading test-runner error reports.

## [0.2.0] - 2026-10-14

### Added

- Ruby-style operators, string interpolation, methods, closures, ranges and
  pipes.
- Loop controls, digit separators and documentation comments.
- Channels, task supervision, resource ownership and private child-process
  communication.
- Unit tests and BDD written in Agentica.
- TCP, TLS and HTTP support on the VM, plus streaming file reads.
- Bytecode compilation, tail calls, execution tracing and improved CLI help.
- Expanded standard library, documentation site and portable Linux releases.

### Changed

- **Breaking:** the C VM replaces the Racket evaluator; seeded random sequences
  change, and asynchronous I/O requires Linux.
- **Breaking:** HTTP and BDD move to standard-library modules with revised APIs.
- **Breaking:** task crashes are isolated; resources close when their owning
  task ends, and tests use a private communication channel.
- **Breaking:** imports omit `.agc`; declarations need blank lines, `##` denotes
  documentation and new builtin names are reserved.
- **Breaking:** string interpolation, splitting and value formatting change;
  missing or empty CA files are errors, and bare process commands use only
  `PATH`.
- Default builds use system OpenSSL and libgc; releases bundle them.
- Adopted Apache-2.0 with the LLVM exception.

### Fixed

- VM shutdown hangs and blocking file, output and process operations.
- Imported type names in output and diagnostics.

## [0.1.0] - 2026-10-04

First release of Agentica, a statically typed language designed for AI agents.

### Added

- Racket interpreter with a CLI for running, checking and inspecting programs.
- Typed collections, structs, functions, modules, JSON and Result error
  handling.
- Stable diagnostics, machine-readable output and execution budgets.
- Tasks, networking, processes, file operations and BDD testing.
- Examples, agent skills and automated releases.

### Changed

- Improved operator diagnostics and internal error reporting.
- `main` returns `Void`; maps preserve insertion order and support fallible
  lookups.

[unreleased]: https://github.com/agentica-lang/agentica/compare/0.52.0...HEAD
[0.52.0]: https://github.com/agentica-lang/agentica/compare/0.51.0...0.52.0
[0.51.0]: https://github.com/agentica-lang/agentica/compare/0.50.1...0.51.0
[0.50.1]: https://github.com/agentica-lang/agentica/compare/0.50.0...0.50.1
[0.50.0]: https://github.com/agentica-lang/agentica/compare/0.50.0-beta.2...0.50.0
[0.50.0-beta.2]: https://github.com/agentica-lang/agentica/compare/0.50.0-beta.1...0.50.0-beta.2
[0.50.0-beta.1]: https://github.com/agentica-lang/agentica/compare/0.49.0...0.50.0-beta.1
[0.49.0]: https://github.com/agentica-lang/agentica/compare/0.48.0...0.49.0
[0.48.0]: https://github.com/agentica-lang/agentica/compare/0.47.1...0.48.0
[0.47.1]: https://github.com/agentica-lang/agentica/compare/0.47.0...0.47.1
[0.47.0]: https://github.com/agentica-lang/agentica/compare/0.47.0-beta.1...0.47.0
[0.47.0-beta.1]: https://github.com/agentica-lang/agentica/compare/0.46.1...0.47.0-beta.1
[0.46.1]: https://github.com/agentica-lang/agentica/compare/0.46.0...0.46.1
[0.46.0]: https://github.com/agentica-lang/agentica/compare/0.46.0-beta.2...0.46.0
[0.46.0-beta.2]: https://github.com/agentica-lang/agentica/compare/0.46.0-beta.1...0.46.0-beta.2
[0.46.0-beta.1]: https://github.com/agentica-lang/agentica/compare/0.45.2...0.46.0-beta.1
[0.45.2]: https://github.com/agentica-lang/agentica/compare/0.45.1...0.45.2
[0.45.1]: https://github.com/agentica-lang/agentica/compare/0.45.0...0.45.1
[0.45.0]: https://github.com/agentica-lang/agentica/compare/0.44.0...0.45.0
[0.44.0]: https://github.com/agentica-lang/agentica/compare/0.44.0-beta.1...0.44.0
[0.44.0-beta.1]: https://github.com/agentica-lang/agentica/compare/0.44.0-alpha.1...0.44.0-beta.1
[0.44.0-alpha.1]: https://github.com/agentica-lang/agentica/compare/0.43.0...0.44.0-alpha.1
[0.43.0]: https://github.com/agentica-lang/agentica/compare/0.43.0-beta.1...0.43.0
[0.43.0-beta.1]: https://github.com/agentica-lang/agentica/compare/0.42.2...0.43.0-beta.1
[0.42.2]: https://github.com/agentica-lang/agentica/compare/0.42.1...0.42.2
[0.42.1]: https://github.com/agentica-lang/agentica/compare/0.42.0...0.42.1
[0.42.0]: https://github.com/agentica-lang/agentica/compare/0.42.0-beta.2...0.42.0
[0.42.0-beta.2]: https://github.com/agentica-lang/agentica/compare/0.42.0-beta.1...0.42.0-beta.2
[0.42.0-beta.1]: https://github.com/agentica-lang/agentica/compare/0.41.0...0.42.0-beta.1
[0.41.0]: https://github.com/agentica-lang/agentica/compare/0.41.0-beta.1...0.41.0
[0.41.0-beta.1]: https://github.com/agentica-lang/agentica/compare/0.40.0...0.41.0-beta.1
[0.40.0]: https://github.com/agentica-lang/agentica/compare/0.39.1...0.40.0
[0.40.0-beta.2]: https://github.com/agentica-lang/agentica/compare/0.40.0-beta.1...0.40.0-beta.2
[0.40.0-beta.1]: https://github.com/agentica-lang/agentica/compare/0.39.1...0.40.0-beta.1
[0.39.1]: https://github.com/agentica-lang/agentica/compare/0.39.0...0.39.1
[0.39.0]: https://github.com/agentica-lang/agentica/compare/0.38.0...0.39.0
[0.38.0]: https://github.com/agentica-lang/agentica/compare/0.37.0...0.38.0
[0.37.0]: https://github.com/agentica-lang/agentica/compare/0.36.0...0.37.0
[0.36.0]: https://github.com/agentica-lang/agentica/compare/0.35.1...0.36.0
[0.35.1]: https://github.com/agentica-lang/agentica/compare/0.35.0...0.35.1
[0.35.0]: https://github.com/agentica-lang/agentica/compare/0.34.2...0.35.0
[0.34.2]: https://github.com/agentica-lang/agentica/compare/0.34.1...0.34.2
[0.34.1]: https://github.com/agentica-lang/agentica/compare/0.34.0...0.34.1
[0.34.0]: https://github.com/agentica-lang/agentica/compare/0.33.2...0.34.0
[0.33.2]: https://github.com/agentica-lang/agentica/compare/0.33.1...0.33.2
[0.33.1]: https://github.com/agentica-lang/agentica/compare/0.33.0...0.33.1
[0.33.0]: https://github.com/agentica-lang/agentica/compare/0.32.0...0.33.0
[0.32.0]: https://github.com/agentica-lang/agentica/compare/0.32.0-alpha.2...0.32.0
[0.32.0-alpha.2]: https://github.com/agentica-lang/agentica/compare/0.32.0-alpha.1...0.32.0-alpha.2
[0.32.0-alpha.1]: https://github.com/agentica-lang/agentica/compare/0.31.1...0.32.0-alpha.1
[0.31.2]: https://github.com/agentica-lang/agentica/compare/0.31.1...0.31.2
[0.31.1]: https://github.com/agentica-lang/agentica/compare/0.31.0...0.31.1
[0.31.0]: https://github.com/agentica-lang/agentica/compare/0.31.0-alpha.1...0.31.0
[0.31.0-alpha.1]: https://github.com/agentica-lang/agentica/compare/0.30.1...0.31.0-alpha.1
[0.30.1]: https://github.com/agentica-lang/agentica/compare/0.30.0...0.30.1
[0.30.0]: https://github.com/agentica-lang/agentica/compare/0.29.0...0.30.0
[0.29.0]: https://github.com/agentica-lang/agentica/compare/0.28.0...0.29.0
[0.28.0]: https://github.com/agentica-lang/agentica/compare/0.27.0...0.28.0
[0.27.0]: https://github.com/agentica-lang/agentica/compare/0.26.2...0.27.0
[0.26.2]: https://github.com/agentica-lang/agentica/compare/0.26.1...0.26.2
[0.26.1]: https://github.com/agentica-lang/agentica/compare/0.26.0...0.26.1
[0.26.0]: https://github.com/agentica-lang/agentica/compare/0.25.1...0.26.0
[0.25.1]: https://github.com/agentica-lang/agentica/compare/0.25.0...0.25.1
[0.25.0]: https://github.com/agentica-lang/agentica/compare/0.24.4...0.25.0
[0.24.4]: https://github.com/agentica-lang/agentica/compare/0.24.3...0.24.4
[0.24.3]: https://github.com/agentica-lang/agentica/compare/0.24.2...0.24.3
[0.24.2]: https://github.com/agentica-lang/agentica/compare/0.24.1...0.24.2
[0.24.1]: https://github.com/agentica-lang/agentica/compare/0.24.0...0.24.1
[0.24.0]: https://github.com/agentica-lang/agentica/compare/0.23.0...0.24.0
[0.23.0]: https://github.com/agentica-lang/agentica/compare/0.22.0...0.23.0
[0.22.0]: https://github.com/agentica-lang/agentica/compare/0.21.0...0.22.0
[0.21.0]: https://github.com/agentica-lang/agentica/compare/0.20.0...0.21.0
[0.20.0]: https://github.com/agentica-lang/agentica/compare/0.19.0...0.20.0
[0.19.0]: https://github.com/agentica-lang/agentica/compare/0.19.0-beta.3...0.19.0
[0.19.0-beta.3]: https://github.com/agentica-lang/agentica/compare/0.19.0-beta.2...0.19.0-beta.3
[0.19.0-beta.2]: https://github.com/agentica-lang/agentica/compare/0.19.0-beta.1...0.19.0-beta.2
[0.19.0-beta.1]: https://github.com/agentica-lang/agentica/compare/0.18.0...0.19.0-beta.1
[0.18.0]: https://github.com/agentica-lang/agentica/compare/0.17.0...0.18.0
[0.17.0]: https://github.com/agentica-lang/agentica/compare/0.16.0...0.17.0
[0.16.0]: https://github.com/agentica-lang/agentica/compare/0.15.0...0.16.0
[0.15.0]: https://github.com/agentica-lang/agentica/compare/0.14.0...0.15.0
[0.14.0]: https://github.com/agentica-lang/agentica/compare/0.13.0...0.14.0
[0.13.0]: https://github.com/agentica-lang/agentica/compare/0.12.0...0.13.0
[0.12.0]: https://github.com/agentica-lang/agentica/compare/0.11.0...0.12.0
[0.11.0]: https://github.com/agentica-lang/agentica/compare/0.10.0...0.11.0
[0.10.0]: https://github.com/agentica-lang/agentica/compare/0.10.0-beta.1...0.10.0
[0.10.0-beta.1]: https://github.com/agentica-lang/agentica/compare/0.9.0...0.10.0-beta.1
[0.9.0]: https://github.com/agentica-lang/agentica/compare/0.9.0-beta.2...0.9.0
[0.9.0-beta.2]: https://github.com/agentica-lang/agentica/compare/0.9.0-beta.1...0.9.0-beta.2
[0.9.0-beta.1]: https://github.com/agentica-lang/agentica/compare/0.8.1...0.9.0-beta.1
[0.8.1]: https://github.com/agentica-lang/agentica/compare/0.8.0...0.8.1
[0.8.0]: https://github.com/agentica-lang/agentica/compare/0.7.0...0.8.0
[0.7.0]: https://github.com/agentica-lang/agentica/compare/0.6.0...0.7.0
[0.6.0]: https://github.com/agentica-lang/agentica/compare/0.5.0...0.6.0
[0.5.0]: https://github.com/agentica-lang/agentica/compare/0.5.0-beta.1...0.5.0
[0.5.0-beta.1]:
https://github.com/agentica-lang/agentica/compare/0.4.1-beta.1...0.5.0-beta.1
[0.4.1-beta.1]:
https://github.com/agentica-lang/agentica/compare/0.4.0...0.4.1-beta.1
[0.4.0]: https://github.com/agentica-lang/agentica/compare/0.3.0...0.4.0
[0.3.0]: https://github.com/agentica-lang/agentica/compare/0.2.0...0.3.0
[0.2.0]: https://github.com/agentica-lang/agentica/compare/0.1.0...0.2.0
[0.1.0]: https://github.com/agentica-lang/agentica/releases/tag/0.1.0
