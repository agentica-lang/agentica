## 5. Values in C

### 5.1 Representation

A value is a 16-byte tagged union passed by value (`vm/value.h` has the
layouts). Tag 0 is Void, so zeroed registers are valid values. Notes the code
does not make obvious:

- **Int, Float.** Int uses `__builtin_*_overflow`.
- **String.** `GC_MALLOC_ATOMIC`, not NUL-terminated by contract. `chars ==
  bytes` means ASCII, so indexing is O(1). Character counts are always computed,
  never read from a file.
- **Bytes.** Immutable, `GC_MALLOC_ATOMIC`. `slice`, `take` and `drop` copy.
  `==` is the builtin `Bytes.equal` (`memcmp`, not constant time), not `EQ`. A
  Map key or Set item hashes its bytes with the tag as SipHash domain, so it
  never equals a String of the same bytes. `to_s` is `<Bytes 3>`; inspect adds
  the first 32 bytes in hex. No JSON form (the encoder fails with
  `RUNTIME-INTERNAL`).
- **List.** Opaque: `struct agc_list` lives in `vm/list.c` and the private
  `vm/list_impl.h`, and every other file uses the API of `value.h` (§17.4,
  [17-lists.md](17-lists.md)). Only a builder writes a list, and only before it
  returns it. It is a persistent vector (a 32-way trie with an inline tail) and
  a list of all Ints or all Floats keeps 8 raw bytes per item, and one of all
  Float32s 4 ([§17.12](17-lists.md#1712-unboxed-numeric-leaves)); the builder
  picks the kind from the values, so a mixed list from hostile bytecode is
  simply boxed.
  `append`, `set` and `get` are near constant time; `take`, `drop`, `reverse`
  and a `concat` with a long right list stay O(n) (§17.2).
- **Map.** A persistent 32-way HAMT (`vm/map.c`) plus a persistent list of keys,
  newest first, which gives the order. A put copies only its path. A delete is
  O(log32 n) amortized along one line of versions: it marks the key's cell dead
  by adding its insertion number to the map's dropped list, and the key list is
  rebuilt (O(n)) once dead cells outnumber live ones. Printing, `keys` and
  `values` walk the key list oldest first and skip dead cells without a key
  lookup. Keys are Int, String or Bytes. String and Bytes keys use SipHash-1-3.
  An Int key is XORed with the key and mixed with MurmurHash3's finalizer: a
  bijection, so two Ints never share a hash and no set of Int keys makes a
  lookup scan. The hash key is seeded once per run from OS entropy
  (`getrandom`, `/dev/urandom`, `rand_s` on Windows), independent of `--seed`;
  tests and the fuzzer use the fixed default key. Iteration order never depends
  on the hash. `Map.delete` of a missing key returns the same map.
- **Set.** The `agc_map` of a Map under its own tag (`AGC_T_SET`): every value
  nil, so the elements are the keys in first-insertion order. `Set.add` of a
  member and `Set.delete` of a missing element return the same map. `==` and
  `Test.eq` compare by size and membership; there is no JSON form.
- **Enum.** Nullary variants are shared, one object per variant, made at load
  time.
- **Result.** `ok()` holds Void. An error holds an `Error` record when the
  program has the builtin struct (`kind`, `message`, `code`, `details`,
  `cause`, `location`), and its String message otherwise (an older front end,
  hand-made bytecode). `agc_vm_init` finds the struct once, by its name and
  exact fields (`rt->error_struct`); the helpers of `value.c` (`agc_error`,
  `agc_error_message`) pick the form, and the builtin's call place is the
  `location` (`agc_error_location`, `vm/diag.c`). An `Error` prints as its
  `error(...)` call without defaults or location, its `to_s` is the message,
  and `==` leaves out `location`.
- **Range.** Immutable. `Range.size` fails with `RUNTIME-INTEGER-OVERFLOW`;
  `Range.to_a` above 1048576 values fails with `RUNTIME-INVALID-COUNT`; `first`
  and `last` of an empty range are an error value.
- **Function value.** `&name` has no captures.
- **JSON.Value.** Big integers stay decimal text until extracted. Object members
  keep their order (a repeated key at its first place with its last value). An
  object of more than 8 members that are not already in key order also has a
  copy sorted by key bytes, which makes `JSON.get` a binary search; smaller
  ones are scanned, and members in key order are their own sorted copy.
- **Handles.** One tag and GC record per kind: Task, Channel, TCP.Socket,
  TCP.Listener, HTTP values, File.Handle and Process.

### 5.2 Safety rules for values

- `value.c` and the inline constructors and checked accessors of `value.h` are
  the only code that reads a union member. Everything else uses the checked
  accessors, which take the VM. A wrong tag is `RUNTIME-INTERNAL` at the
  program span. The accessors of the common types are `static inline`, with
  one out-of-line failure (`agc_wrong_tag`): the interpreter calls two or
  three on most instructions, and as calls into `value.c` they cost more than
  the `ADD_I` they served.
- `CALL_BUILTIN` checks each argument's tag against the builtin's parameter
  tags. Builtins check list and map elements when they touch them.
- `FIELD`, `PAYLOAD` and `STRUCT_WITH` check against the value's own size, not
  only the tables (4.2). The C creators of a record go through
  `agc_builtin_struct`, which checks the name, the count and the field names.
- A builtin that reads a builtin record (`HttpWire.Header`, `HttpWire.Request`,
  `HttpWire.Response`, `File.Info`, `Process.Output`) finds its struct by exact
  name and fields (`agc_builtin_struct`, `vm/builtins.c`). If the struct is
  missing, it fails with `RUNTIME-INTERNAL`. The loader does not check these
  records.
- Every String constructor validates UTF-8 (no overlongs, no surrogates, at most
  U+10FFFF) or decodes with U+FFFD: argv, `Dir.list`, stdin, process and socket
  text, JSON `\u` escapes.
- Size arithmetic goes through checked helpers (`agc_size_add`, `agc_size_mul`).
  An overflow is an out-of-memory failure (6.3).

### 5.3 Boehm rules

- Objects holding `agc_value`s use `GC_MALLOC`. Strings and byte buffers use
  `GC_MALLOC_ATOMIC`, which is not zeroed, so no code exposes an unfilled tail.
- Never store a GC pointer in `malloc` memory, in an atomic object or in a
  `_Thread_local`: Boehm does not scan them. Pointers are never tagged. The
  exception is `handle->data` and `SSL_set_app_data`, which may point to a GC
  object only while the resource registry also roots it (10.2).
- No GC finalizers for OS resources. Closing is explicit (10.2). The finalizers
  only give back `malloc` memory: a `TLS.Context`'s count on its TLS config
  (10.3), the key of an `OpenSSL.PKey` and a `Native.Waker`'s count (§16.9).
  `GC_set_finalize_on_demand(1)` keeps them out of allocations: they run at the
  start of a scheduler's next task. They are registered with
  `GC_REGISTER_FINALIZER_NO_ORDER`, the macro that matches `GC_MALLOC_ATOMIC` in
  the GC-debug build.
- `agc_free` gives an object back before a collection. It is only for an
  object the VM made with `agc_alloc` and reaches through one owner: the state
  of a block call (`map`, `filter`, `each` and the others, and a stepper) and
  a filter's kept items, freed when the call ends (`finish_native` in
  `vm/interp.c`); the barrier of a callback of native code is part of its
  level's stack and is not freed. The fuzz build keeps the block, since
  `agc_release_all` frees it.
- `agc_weak` (`vm/value.c`) is the one weak reference (an `Address`'s
  channel). It is registered with `GC_GENERAL_REGISTER_DISAPPEARING_LINK`: the
  plain `GC_general_register_disappearing_link` clears a live object's link in
  the GC-debug build. It is read under `GC_call_with_alloc_lock`, since the
  collector clears links with that lock held.
- Roots (runtime, schedulers, program, tasks) live in GC objects reachable from
  the runtime struct, never in mutable static storage (10.2.3).
- Heap growth: `agc_init` sets the free-space divisor to 2 (libgc's default is
  3), so more is allocated between collections. `GC_FREE_SPACE_DIVISOR` in the
  environment still wins.
- Heap floor: `agc_init` grows the heap to 32 MB (`AGENTICA_GC_HEAP`; libgc's
  `GC_INITIAL_HEAP_SIZE` wins when set), and libgc collects only when that
  space is used up. libgc counts pointer-free bytes at a quarter, so a server
  whose heap is mostly text collected every 2 MB without it, with every thread
  stopped.
- Returning pages: `AGENTICA_GC_UNMAP` sets libgc's threshold at startup
  (default 6 collections, libgc's own; `off` keeps the pages). Unmapped pages
  still count toward the floor and `--max-heap`. The live estimate subtracts
  free bytes from heap size, both including unmapped pages. For the limit on
  outside allocations, both counters exclude them, so the difference is the
  same. `GC.start` collects until two collections in a row free no block (3 as a
  rule, at most 8), whatever the threshold: libgc skips blocks freed in the last
  two collections, and the free blocks that a late one joins.
- Growth from the live data: after each collection `vm/value.c` sets libgc's
  minimum allocation before the next one (`GC_set_min_bytes_allocd`) to twice
  the live bytes at divisor 2 (times 2 / divisor otherwise), at most 256 MiB
  and under `--max-heap` at most half the room left; libgc takes the larger of
  that and its own rule. A program with a large live set, which every
  collection marks whole, then collects about half as often, for a heap of
  about three times its live data (#2077). `AGENTICA_GC_HEAP=0` turns it off
  with the floor. libgc keeps no count of live bytes: the estimate is the
  blocks in use after a collection less the garbage its lazy sweep finds in
  them before the next collection, which sweeps every block first when
  allocation or `GC_gcollect` starts it. Garbage left unswept (a collection
  started another way) counts as live, so the estimate errs high. The
  estimate lags one collection; `agc_gc_collect` (the hand-off from the front
  end to the program) drops it, so the compiler's live data does not size the
  program's first interval. The young chunks that tasks and pools hold
  (`agc_young_bytes`, `vm/nursery.c`, read when the collection ends) are
  taken out of the estimate: they are in use, and counted as live they sized
  the heap to three times them.
- Young chunks (`vm/nursery.c`, #1695) are on by default (`all`) when
  `AGENTICA_GC_YOUNG` is unset or empty. Builds without libgc default to
  `off`, and ASan always runs with young chunks disabled.
  `AGENTICA_GC_YOUNG=off` turns them off. The constructors
  of strings, bytes, ranges, structs, enums, results, closures, list and map
  nodes and JSON nodes call `agc_alloc_young`: under 4 KiB, a task that has
  made 32 KiB of them bump-allocates, from its next turn on, in chunks of
  32 KiB, doubling to 1 MiB, which it takes from libgc (pointer-free values in
  a chunk of their own), so libgc's lock is taken once per chunk (#2175). A
  struct, an enum or a closure too big for a chunk is a part of the window by
  itself. `run_task` makes the task's space the thread's around the turn;
  other threads and code outside a turn allocate as before, and `finish_task`
  lets the chunks of every ending task go.
- A chunk that is let go is used again. Each scheduler has a pool
  (`agc_vm.young_pool`): up to two chunks of each size and kind and 4 MiB in
  all, which only its thread reads and writes. A window's chunks go there when
  the window is let go, and the next task that needs a chunk of that size on
  that scheduler takes one from there before it asks libgc, so a task that
  allocates in a loop gets its own chunk back and libgc sees only what survives.
  A chunk with pointers is cleared when it goes in, so it holds on to nothing
  and reads as zero when it comes out. A pool that is full gives the chunk back
  to libgc, and a scheduler empties its pool before it waits for work, so idle
  schedulers hold no chunk. A collection frees no chunk of a pool, so under
  `--max-heap` a scheduler that lets a chunk go while three quarters of the
  limit are in use (`agc_heap_tight`) empties its pool and keeps none: each
  thread drops its own, so no thread reaches another's pool. The pointer-free
  chunk that a task keeps across an evacuation goes to the pool when the task
  lets its rest go. A part that is no chunk (a big struct) always goes back to
  libgc. So with `all` a pointer that an evacuation or an escape missed reads
  another task's values, or zero: the check mode, where no chunk is used again,
  is what shows that there is none, and the GC stress build fills every part
  that is let go with the byte `0xEE`, which is no value.
- At the start of a turn, once the task has bumped 1 MiB since the last time, or
  the bytes of the registers up to its top frame when they are more, up to 16
  MiB (`YOUNG_DEEP`: the evacuation reads them all, so a task deep in a
  recursion does not pay for that at every MiB, and the cap bounds what it holds
  in chunks and what one evacuation copies; once three quarters of `--max-heap`
  are in use, `agc_heap_tight`, 1 MiB is the mark again, since a collection
  frees no chunk of a window), `evacuate` (`vm/task.c`) copies the young values
  that the task's frames reach into libgc, with a table that keeps their
  sharing, and points the roots at the copies: the registers of its frames and,
  for a native frame (`agc_native_evac`), its list, block, accumulator, item and
  cursor, the items its list builder has written and a filter's kept items,
  which are forwarded in place, each once. A builder's list that is in the
  window is built again in libgc with the items written so far
  (`agc_list_builder_evac`). Each layout copies its children
  (`agc_list_evac_scan`, `agc_map_evac_scan`, `agc_json_evac_scan`); a list leaf
  in a collector slab (a big build) that holds young values is copied too. Then
  the window's chunks are let go. The table (object in the window to its copy)
  belongs to the task and lasts for the window, so the escapes below and the
  evacuation share it: a value leaves the window once, however many tasks get
  it. The parts of a window are kept sorted by address, so the test "is this
  object young" is a binary search. What only a task with chunks needs (the
  table, the held parts, the count of bytes) is in an `agc_young_window` made
  with the first chunk, so a task without chunks stays small. A `gc` trace line
  `evacuate task= copied= registers=` reports each one, with the size of the
  task's register file after it and the copies that it made itself (not the
  escapes before it). The GC stress build evacuates at the start of every turn
  after one that bumped.
- A window's bytes do not say what its values keep alive: in a dropped list a
  string of 20 KB, which is in libgc, takes about 33 bytes of the window, so 1
  MiB of such lists can keep 640 MB (#2433). So the big objects count too:
  `large_block` (`vm/value.c`, 2 KiB and more) adds each to the task that the
  thread runs, and the end of the turn adds them to its window
  (`agc_young_settle`). An evacuation is also due at the start of a turn after 8
  MiB of them (`YOUNG_LARGE`), or the bytes of the registers when they are more,
  up to 16 MiB; the mark for the chunks of a parked task and the budget below
  take them as bytes of chunks. A String or Bytes of 2 KiB or more that the task
  receives from a channel counts the same way (`agc_young_received`), the same
  value several times in a row once between two collections, so passing one big
  value round causes no evacuation each turn. The count does not see a big value
  inside a struct or a list that another task made, nor one that `Task.await` or
  `ATS.get` gives. For those a task with a window also evacuates at the start of
  its first turn after a collection (`agc_young_collected`): what the window's
  dropped values held in that collection, the next one frees. Without
  `--max-heap` they can so still keep a few hundred MB, as each collection
  counts them as live and sizes the next interval from them. After an evacuation
  that came before 1 MiB was bumped, the next chunk with pointers starts at 32
  KiB again: the next size would be cleared and scanned mostly empty.
- The escape barrier: `agc_escape(v)` returns `v` with what it reaches in the
  running task's chunks copied into libgc. A store of a value where another
  task can read it, or in an object that no evacuation follows, stores the
  result, so an evacuation only has to follow the task's own frames. The
  sites: `Channel.send`, `Address.send`, a monitor's notice and a close reason
  (`vm/channel.c`); `ATS.put`, `put_new`, `add` and `push`; the captures and
  arguments of a spawned task (`make_child`); a task's result (`run_task`); a
  monitor's and a trap's wrap; the logger registry; a `Lazy` node; a test case
  and a test note; the keys of a compacted map key list; the context of a job
  (`start_job`); the text of a print that parks for room in the output (`put`
  in `vm/output.c`); the function of a `Native.callback` that the run keeps
  for its signature; the label of a profile section (the shared `[overflow]`
  one too); the texts of a crash, when its task ends (`finish_task`); the
  error of a `Test.skip`, which the test runner knows by its address; the step
  of a `Lazy` zlib node. The FFI's memo of signatures, keyed by the address of
  the String, does not keep a signature that is in a chunk. A list that a
  builder made outside the window (before the task took chunks, or built again
  by an evacuation) gets its young items copied when the builder finishes
  (`agc_list_evac_inside`). The Globals table needs no barrier: a task whose
  bottom frame is the entry function, the only one that writes it, makes its
  values in libgc.
- From publication (`agc_io_start` and its forms, `agc_io_compute`, or
  `agc_io_detached` for work such as output drain or file close) through
  `drop`, a job's data, buffers and callbacks hold malloc'd copies or
  values escaped with `agc_escape` and kept by its context. Libgc does not
  scan malloc'd data. A job must never borrow pointers into a task's chunks
  or registers: it can outlive a timeout or cancel. The task keeps no young
  window for the job and is evacuated like any parked task: at the end of
  the turn that parks it, at a collection and at the start of the turn
  that takes the result.
  `start_job` escapes the context. A native `compute def` or `main def` is the
  only job that reads VM values in place. `module_call` escapes its argument
  list before the call, and the context keeps the escaped values.
  A stepper's state lives in libgc and is a root: its `evac` hook
  (`agc_stepper`, `vm/port.h`) gives the evacuation every value it holds and
  points again what it derived from one (the bytes of a text).
  `agc_task_stepper` refuses a stepper without a hook. The barrier of a native
  callback has none and does not go through it: only the start and the end
  of a turn evacuate, and the barrier is on no stack then. The child of a
  session of `std/code` runs without young chunks, whatever the setting: it keeps
  the answer of an entry across a wait.
- An evacuation also runs at the end of a turn, before the park is published
  or the task is queued again, and then lets every chunk go, the pointer-free
  one too (`agc_young_idle`). When the turn ends parked: once the task has
  bumped its mark, or holds four times the mark in chunks (the pointer-free
  chunk that the last evacuation left it, which stays whole while its rest is
  the window). The mark is 64 KiB, or the bytes of the registers up to the top
  frame when they are more: the evacuation reads them all, so a task that
  parks deep in a recursion does not pay for that at every park. A task parked
  under both marks keeps its chunks, usually about 64 KiB, under 256 KiB.
  When the task yields: while the chunks of the tasks that can run, with their
  big objects, are over 32 MiB together, or an eighth of `--max-heap` when that
  is less (`agc_runtime.young_taken`, `YOUNG_BUDGET` in `vm/nursery.c`), for a
  task that holds its share, the budget by the number of tasks, and at least the
  bytes of its registers. A sum over the budget has a task with its share, so
  those evacuations bring it down (but for a task whose registers are more than
  its chunks); a parked task that kept chunks is not in the sum
  (`agc_young_parked`), which it could only pin. So many tasks that run in turns
  hold about the budget, not a window each.
- A collection takes the chunks of every task that is parked with some. A task
  cannot know when it parks whether it waits for long, so the marks above keep a
  short wait cheap, and the collection decides later, as a collector retires the
  allocation buffers of its threads. A task that parks with chunks is listed
  (`agc_runtime.young_parked`, under `rt->sync`, once: `agc_task.young_listed`).
  The collector's callback runs with its lock held and maybe the world stopped,
  so nothing is evacuated there. Between two turns each scheduler compares the
  number of collections (`agc_gc_number`) with the one of the last sweep
  (`agc_runtime.young_swept`), and the one that moves it on by a CAS takes the
  whole list (`young_sweep`, `vm/task.c`). It takes each task the way the task's
  own turn had it, PARKED back to PARKING: a waker only marks the task, a
  canceller leaves it to this end, and the pending slot of a timer (a channel
  wait with a timeout whose clock has not started, `start_pending` in
  `vm/timers.c`) keeps a task it finds PARKING, which before could only mean a
  task already woken. The sweep evacuates the task, lets every chunk go to the
  collector (not to the sweeper's pool, which a busy scheduler would keep for
  nobody), and publishes the park again (`publish_park`, the same end as a
  turn's). A task it finds PARKING is still in the turn that listed it and goes
  back on the list; one that runs or is queued lists itself at its next park.
  Schedulers that sleep are not woken: while no task runs nothing allocates,
  so no collection runs. The marks of a park stay: they bound what parked
  tasks hold between two collections.
- `AGENTICA_GC_YOUNG=check` (Linux and macOS; a start error on Windows, `off`
  in ASan builds) is `all` with chunks that prove the two rules above
  (`vm/nursery_posix.c`). A chunk is a mapping outside libgc; libgc scans the
  ones with pointers through its other-roots hook (`GC_set_push_other_roots`,
  the list changed under its lock). When a window is let go, the pages of all
  its chunks are replaced by a mapping without access, the pointer-free ones
  too, so the addresses are not given out again (the last 8192 ranges; older
  ones go back to the system). A later access faults: the handler prints
  `agentica: young check: access at ADDRESS, in a chunk that task N let go,
  from task M (a missed root | a missed escape)` and a backtrace, and the
  process dies of the signal. The mappings are outside libgc, so the bytes of
  those that have pages count against `--max-heap` with the heap
  (`agc_heap_take`, the one count of memory outside the heap, which a JSON
  parse uses too). They are checked when a chunk is mapped, not when the heap
  grows, so in this mode the limit is approximate.
  Nothing is exempt: a task that prints or crashes is checked like any other.
  `make vm-gc-stress` runs the goldens in this mode, and the weekly sweep the
  VM test modules (`make sweep-young-check`).
- Known limits. An evacuation clears the registers above the task's frames,
  which held stale pointers into the window, and first halves the register file,
  and the array of frames, when a deep call left it more than four times what is
  in use, from the second evacuation in a row that finds one so. A register of a
  live frame that the frame has not written yet holds what an earlier call left
  there since the last evacuation, a value of the window, which is copied like
  any other. A root that points into a chunk let go would be taken for a young
  value once that chunk is used again: the check mode ends the run with
  `a stale root` when an evacuation or an escape meets one (`agc_young_stale`).
  ASan builds never use chunks.

### 5.4 Shared small values

`agc_runtime` (`vm/port.h`) holds objects that `agc_vm_init` makes once and the
builtins return every time a program computes them: `empty_list`, `empty_map`
and `empty_set` (the Map and the Set are one `agc_map` under two tags),
`empty_string` and the 128 one-character ASCII Strings (`chars[128]`).
`agc_small_string` (`vm/value.c`) returns the shared String for no bytes or one
ASCII byte, else a new one; the other paths read the table directly. Callers:
`rg agc_small_string vm/`.

Why it is safe:

- **Immutable.** Only objects from `agc_new_*` are written, and only before they
  are returned. `List.append` and `List.set` copy, then write into the copy, so
  `list_slice` must keep returning a fresh list. Any future update in place
  (transients, §10.2.3 of `docs/vm/10-io-multicore.md`) must treat the shared
  objects as never unique.
- **No identity.** `==` compares Strings by bytes and does not apply to lists
  or maps; there is no object id and printing shows no addresses, so sharing
  cannot change output.
- **GC and threads.** The table is a GC object reachable from every scheduler,
  and strings are atomic. The runtime is read-only after start-up, so
  schedulers read the table with no lock.

Every shared path keeps the turn cost it had, since the cost rule reads sizes
and not objects.

### 5.5 Why a value is 16 bytes

A value is a `uint32_t` tag and an 8-byte union: 12 bytes of data and 4 of
padding, passed in two registers by the SysV x86-64 ABI. `Int` and `Float`
never allocate, and `Int` is 64-bit with overflow a runtime error. Boehm is
conservative and compiled with `ALL_INTERIOR_POINTERS`, and it reads heap
objects, stack and roots only at 8-byte aligned offsets. Alternatives weighed:

- **Packed struct (12 or 9 bytes): rejected.** Boehm reads only aligned words,
  so in an array of 12-byte values every second payload is invisible and a live
  object would be freed. Also unaligned loads, no atomic access, and a struct
  with unaligned fields is class MEMORY in the SysV ABI, so calls get worse.
- **NaN-boxing (8 bytes).** A 64-bit `Int` does not fit in the free bits, so
  large Ints need heap boxes or the language must narrow `Int`.
- **Low-bit pointer tagging (8 bytes).** Works with Boehm, but Ints become 62
  or 63 bits (a language change) and Floats need heap boxes.
- **Struct of arrays (9 bytes).** A 1-byte tag array beside the 8-byte payloads
  keeps alignment, but every container manages two arrays and rebuilds an
  `agc_value` on every read.

The direction, if memory or speed ever asks: use the static types, which make
most tags redundant, as the unboxed `List[Int]`, `List[Float]` and
`List[Float32]` do
(`docs/vm/17-lists.md` §17.12). Typed registers belong to the JIT (§6.4).
`Int` stays 64-bit, pointers stay aligned and visible to the GC, and
`agc_value` stays the general form in registers, calls and generic code.
Measure first (wall time and peak RSS on the server and cross-language
benchmarks): change the value layout only if value size, and not lists or
dispatch, is the limit.

## 6. Execution

### 6.1 Stack, call depth and steps

- Each task owns a register array and a frame array, both GC memory, grown by
  doubling. A call grows the registers to the callee's declared count and new
  registers are zeroed. Frames hold base offsets, never raw pointers. A native
  frame (4.3) has a state pointer, so code that walks frames checks it first.
- The interpreter is one `switch` loop. Agentica calls push frames and never
  recurse on the C stack, so a task switch only changes the current task.
- The loop keeps the top frame's code, span table, register window and next
  `pc` in locals, and reloads them only after an instruction that changes the
  frame stack or can move the frame or register arrays (`CALL`, `CALL_VALUE`,
  `TAIL_CALL`, `RETURN`, a failing `TRY`, a builtin that pushes a native frame).
  A builtin that returns normally leaves them valid: frames and registers are
  pushed only by the interpreter, on the running task. The saved `pc` of the
  frame is still written before each instruction runs, because a failure, a
  park and a yield read it.
- Before `CALL`, `CALL_VALUE` or a callback push, a call depth at the limit
  fails with `RUNTIME-STACK-OVERFLOW` at that instruction's span. The limit is
  10000, or `--max-depth N`, up to 1000000 (`agc_runtime.max_depth`, set before
  the run starts; compiled code holds it as a constant). `main` runs at depth 1.
  Native frames do not count, and each task starts at 0. `TAIL_CALL` replaces
  the frame, so it neither checks nor changes the depth.
- The register array is capped at 2^24 per task, and passing the cap fails the
  same way. A valid program reaches it only with more than about 1,600 registers
  per frame at the default depth, or 16 at the largest `--max-depth`.
- A tail call removes frames, so a deep tail-recursive loop runs without
  overflow. `TAIL_CALL` sets the `tail` flag of the frame it reuses, and a frame
  that `CALL` or a native pushes starts with it clear. Those stores, plus the
  span of the spawning call that a task keeps (`spawn_span`), are all the stack
  trace costs while a program runs.
- The stack trace is built when the program fails (the shape is in
  [`02-reference-behavior.md`](02-reference-behavior.md)). `agc_fail` and
  `agc_fail_text` call `agc_stack_capture` (`vm/diag.c`) before the `longjmp`,
  only while a task runs (`vm->in_turn`). It keeps the 15 innermost and the 5
  outermost lines in `outcome.stack`, a fixed array: it allocates nothing, so it
  cannot fail, and it reads at most the frames of one task (the depth is
  capped), twice. A caller's place is the span at its saved `pc - 1`, with
  `pc` clamped to the code; a function or span index out of range (a
  hand-built program) drops the frame or uses span 0, so a hostile `.agcb`
  cannot make the walk read out of bounds. The lines are copied at the failure
  because the outcome is printed later, when the failing task's frames may be
  freed.
- `steps_left` is an atomic `int64_t`: the limit, or `INT64_MAX` without one.
  All tasks share it. A turn takes it in batches (10.2.1). `STEP` compares
  against a "next stop" counter. Long builtins and opcodes charge their work to
  the turn only, never to `steps_left` (10.2.1).

### 6.2 Failure, exit and cleanup

- A runtime diagnostic always ends the run. `agc_fail(vm, code, message, span)`
  records it and `longjmp`s to the `setjmp` in `agc_vm_run`, which runs cleanup
  and returns an outcome (done, exit code or diagnostic) to the driver. Only the
  driver (`agentica.c`, `launch.c`) prints and exits. `System.exit`
  takes the same path.
- `agc_fail` is called only from interpreter and builtin code on the VM's own C
  stack, never from a libuv or OpenSSL callback. Non-GC resources are registered
  before any call that can fail. Locals that live across `setjmp` are
  `volatile`.
- Cleanup is one exit path (`agc_launch_settle` in `vm/launch.c`, 10.2.2): kill
  and reap the children, flush stdout, stderr and the files, then `_exit`. It
  runs on a normal end, on `System.exit`, on a diagnostic, on the step limit and
  on a stop signal (`SIGINT`, `SIGTERM`, `SIGHUP`, `SIGUSR1`, `SIGUSR2`, or
  `SIGQUIT`, which exits with 131) that no `System.subscribe` takes. After a
  stop signal the VM ends by that signal. A second stop signal ends it at once,
  but only after the children are stopped. The out-of-memory and GC abort exits
  (6.3) and `SIGKILL` run no cleanup.
- On Windows, `SIGINT`, `SIGBREAK` and `SIGHUP` take the same path
  (`vm/loop.c`), and the kill-on-close job object of 10.4 ends the children of
  a VM that is killed.

### 6.3 Out of memory and GC aborts

At startup the VM sets `GC_set_oom_fn` and `GC_set_abort_func`. Their handlers
allocate nothing, write one fixed line with `write(2)`
(`agentica: out of memory`, or `agentica: internal GC error` for an abort)
and call `_Exit(70)`. There are no atexit handlers and no stdio flush, so
buffered stdout is lost. When several threads run out of memory together,
the first writes the line; a later one waits at most 100 ms for it, then
exits. The handlers do not stop the children either: they
see EOF or `EPIPE` and end by themselves (10.4). libgc warnings are
ignored (`GC_set_warn_proc`), so they never reach the program's stderr.

`--max-heap SIZE` (bytes, or with `K`, `M` or `G`, up to `1024G`) is a heap
limit for the program's run: `GC_set_max_heap_size`, with two retries
(`GC_set_max_retries`), so libgc collects before it gives up. The out-of-memory
handler then writes `agentica: RUNTIME-HEAP-LIMIT: ...` instead (one JSON
object with `code` and `message` under `--json`) and ends the same way, with
`_Exit(70)`: the line has no span, because the handler has no task and cannot
allocate. Three things to know:

- The limit is on the collector's heap of the process. It starts at the heap
  floor (32M, `AGENTICA_GC_HEAP`) and holds what compiling the program used
  when the run starts from a source file, so a smaller limit only stops the
  heap from growing.
- yyjson's memory is malloc'd, outside that heap. Under a limit `JSON.parse`
  gives it a counting allocator (`vm/json.c`), which adds to the one count of
  memory outside the heap (`agc_heap_take`); the mappings of the young check
  mode (§5.3) are in it too. That memory is checked against the limit when it
  is taken: bytes that do not fit get one collection first, since the heap
  may be full of garbage, and then end the run the same way. Other malloc'd
  buffers (I/O, zlib, TLS) are not counted; their builtins take their own
  `max_bytes`.
- A native call that knows its memory before it takes it reserves it in the same
  count with `agc_heap_try`, on the scheduler, and gives an error `Result` when
  it does not fit, after the same collection, so each refusal may cost one (none
  when the counted memory alone reaches the limit). The key derivations
  (`vm/crypto.c`) do so from the call, their time in the pool's queue included,
  until the job is freed. An owned buffer of native code (`new_buffer` in
  `vm/ffi.c`) does so until `free_native` frees its memory, and one that does
  not fit is `RUNTIME-INVALID-COUNT`; the copies of `C.String` and `C.Bytes`
  values live only for their call and are not counted. The heap's own growth is
  checked against `SIZE` alone, so a heap that grows beside that memory can take
  the process past it: at most `SIZE` of heap and `SIZE` of counted memory.
- A build without the collector (`AGC_NO_GC`: the sanitizers) frees nothing,
  so it counts the bytes it hands out from the start of the program.

### 6.4 JIT

The JIT (`vm/jit/`) compiles hot functions to x86-64 (Linux, macOS and Windows)
or arm64 (Linux and macOS) machine code. Other hosts run the interpreter. The
JIT changes no exit code, output, diagnostic, span or step count
(`tests/test_vm_jit.py`).
`vm/jit/jit.h` is its only boundary with the interpreter: the interpreter asks
for a function's code, enters it at the frame's `pc`, and handles the exit it
returns.

- **Modes.** `--jit MODE`, or `AGENTICA_JIT` (the flag wins): `off`, `on` (the
  default) or `always` (every function at its first entry, for tests). At the
  start of a run `on` decides every function once (`agc_jit_settle`), in time
  linear in the program. The policy lives in `vm/jit/jit.c` (the thresholds are
  constants there). In short: a function with a loop is compiled at its 100th
  entry once enough entries were passes, unless one of its innermost loops
  leaves compiled code too often (a builtin that may park counts as three
  exits); a function without a loop gets code only for native calls, when none
  of its instructions leaves compiled code, and, as a function value of 12
  instructions or more, for the blocks of native frames that the interpreter
  runs (a Lazy terminal called from interpreted code).
- **The front end** has the JIT too, with `on` for `on` and `always` alike, but
  only after its first 16,000 turns (`FRONT_END_JIT_TURNS` in `vm/launch.c`,
  about 0.5 s): the start of the JIT costs it some 20 ms, which a shorter run
  does not win back. The flag does not win here: `off` in either of the two
  keeps the front end in the interpreter, and so does `AGENTICA_PERF_MAP=1`,
  whose map is of the program. Its code memory is unmapped before the program
  that it hands over starts. The test-only `AGENTICA_VM_TEST_FRONT_END_JIT`
  takes `on` or `always`, from the first turn, or the number of turns to wait.
- **Two code generators.** The default one is our own: `vm/jit/walk.c` and the
  emitters `vm/jit/emit_x64.c` and `vm/jit/emit_a64.c`. The second one is
  AsmJit (`vm/jit/asmjit_lower.c` and `vm/jit/asmjit_emit.cc`), experimental, on
  Linux x86-64 and arm64 only and off by default:
  `AGENTICA_JIT_GENERATOR=asmjit` turns it on, with any mode (errors: §9). One
  generator writes the code of a whole run
  (`agc_jit.asmjit`, which `compile` in `vm/jit/jit.c` reads), since the code of
  one cannot call the code of the other. The policy, the exits and the helpers
  are the same. The points below are the default generator's; "AsmJit" at the
  end says what differs.
- **Native calls.** A `CALL`, or a `CALL_VALUE` (a block, a closure or `&name`),
  of a function that has code is a native call: compiled code pushes the frame
  and calls the callee's code, up to `AGC_JIT_NATIVE_DEPTH` (256) deep; the
  callee's `RETURN` pops it. A `TAIL_CALL` of a function that has code replaces
  the top frame in place, as the interpreter does, and nests nothing on the C
  stack. A call that cannot be native (no code, the frames or registers would
  grow, or a tail call of more than `AGC_JIT_TAIL_PARAMS` arguments) takes an
  exit.
- **Exits.** Three kinds of builtin matter. A *direct* builtin only returns a
  value: it may allocate, do work that grows with its arguments, charge turn
  cost and fail, but it never parks, starts a block or a native frame, moves
  frames or yields halfway (`==` on two large equal values runs whole in one
  turn, and the task yields after it returns). A *leaf* builtin is a plain C
  call that also never charges turn cost, and its work is bounded. A *block
  call* is a builtin row with a native kind (`map`, `filter`, `reduce` and the
  others): its block runs in compiled code when it has code. Compiled code calls
  a direct builtin itself, and a leaf builtin when a native call is below it, so
  the native calls stay on the C stack; a leaf at native depth 0 takes the
  `INTERPRET` exit, which costs less than the catch of the call. A few hot
  leaves, and direct rows that charge nothing (the prefix and suffix tests),
  that cannot fail once their arguments pass a check (`plain_leaves` in
  `vm/jit/jit.c`) are called at any depth with no catch and no tail. The code
  reads a list's length (`LIST_LEN`, `List.size`) and a `LIST_GET` of the tail
  itself, for 8-byte and 16-byte items (§17.12); an item of the trie, or of a
  `List[Float32]`, goes through `agc_op_list_get`. It reads `Bytes.length` and
  the byte of `Bytes.at` itself too; an index outside the bytes takes the
  `INTERPRET` exit, and the interpreter fails as it does. A Float operator or
  `<` and `<=` on two Floats is inline, with the result bits of the interpreter
  (of two NaNs in `+` or `*` either one may be the result: a C compiler may
  exchange those operands, so the VM does not promise which);
  two `Float32`s, a zero divisor and a wrong tag go through the opcode's helper
  (`agc_op_add_f` and the others). `Bytes.at` fails
  after its checks, so it is in `plain_leaves` only to run inline, and is never
  called from compiled code.
  Compiled code returns `{status, pc}` at its first exit, and `run_compiled` (`vm/interp.c`) handles it as the
  interpreter handles the instruction at `pc`; the exit kinds are the
  `AGC_JIT_EXIT_*` values of `vm/jit/exits.h`. A block's `RETURN` to a block call
  that calls the same function again takes no exit: the block's frame starts
  over in place (`agc_jit_block_return`), and a turn that its cost ends yields
  at pc `AGC_JIT_PC_RESTART` so the frame's pc stays 0.
- **Helper contract.** The machine code never fails itself. Its `agc_op_*`
  helpers (`vm/core.h`) return an `agc_status`; a status other than `OK` makes
  compiled code return as an exit, and the interpreter raises the failure at the
  span of the instruction at `pc` (`WRONG_TAG` at span 0), after `run_compiled`
  sets `frame->pc` past that instruction for the stack trace. Helpers charge no
  step and no turn cost; the caller does. Compiled code never calls `agc_fail`
  itself. A direct or leaf builtin is called through `agc_jit_call_builtin` or
  `agc_jit_call_leaf`. On Windows x64 `longjmp` unwinds the stack, and JIT
  frames have no unwind info, so there the call sets `vm->jit_catch`: a
  failure jumps back to it and not across compiled code. Elsewhere
  `siglongjmp` only restores registers, so the call sets no catch
  (`rt->jit_unwinds`) and a failure jumps from the builtin to the turn's
  target: the frames it crosses hold nothing to undo, and a `setjmp` per call
  cost up to 17% of a loop of direct builtins (#1599). The builtin's registers
  stay in the frame's register file during the call, so the collector sees
  them.
- **Code.** Each instruction has its code, emitted in one pass over the
  bytecode; the register conventions are in the headers of `vm/jit/emit_x64.c`
  and `vm/jit/emit_a64.c`. Inside a block (the instructions between two jump
  targets) the pass keeps the tag each register is known to hold, so a tag an
  earlier instruction checked or wrote is not checked or written again. It
  forgets them at a jump target and after every instruction without a case in
  `track_tags` (`vm/jit/walk.c`): a call, a builtin call, an instruction that
  is one helper call and one without code. The inline rows (`List.size`,
  `Bytes.length`, `Bytes.at`), a `STEP` (its slow exit included) and an inline
  instruction whose failed check sends that one instruction to the interpreter
  keep them, and so does a Float instruction, whose helper writes only its
  result. On x86-64 the code of an Int instruction, a `MOVE`, a `CONST`, or a
  Float negation or compare on known tags also leaves its result in `rax` for
  the next instruction. The frame's register always holds the value too: the
  entry table has every pc, and an entry at an instruction that reads `rax` goes
  through a stub that loads it first. On arm64 the thread that runs compiled
  code first runs `isb` (`agc_jit_sync`), as the code may come from another
  thread. On
  Linux each seal runs membarrier's `SYNC_CORE`, registered by the launch before
  any other thread starts, so a native call branches without `isb`; where that
  fails (an old kernel, seccomp) and on macOS, a native call runs `isb` first
  (`agc_jit_use_sync`).
- **Code memory.** At most 64 MiB per run (`AGC_JIT_CODE_CAP`), reserved in
  chunks that double from 1 MiB. Code is written read-write, then sealed
  read-execute (`mprotect`, `VirtualProtect` on Windows): no page is writable
  and executable at once, and a sealed page is never written again. Only the
  scheduler that claims a function compiles it; another scheduler interprets it
  until its code is published. A function without a loop waits in a 16 KiB batch
  that is sealed with the next function compiled to run at once, so the callees
  of one loop body can share a seal. After a memory failure nothing more
  compiles.
- **Compile budget.** Each compile takes the function's instruction count plus
  32 units from `AGC_JIT_BUDGET` (1,000,000). A unit counts work, not time, so
  every host compiles the same functions. The first compile that does not fit
  the budget or the code memory stops compiling for the rest of the run.
  `AGENTICA_VM_TEST_JIT_BUDGET=N` gives a test a smaller budget.
- **Perf map.** With `AGENTICA_PERF_MAP=1` (any POSIX host), each function is
  added to `/tmp/perf-PID.map` when its code is published, so `perf report`
  names compiled code. The file is used only when it is a regular file of the
  user who runs the VM with one link.
- **Why the policy.** Each point was measured on `benchmarks/programs/`.
  - A function without a loop runs each instruction once per entry, so the
    entry, the exit and the `RETURN` cost more than they save; it still gets
    code for native calls, so a call on a rare path (`Logger.debug`) costs
    nothing on the common one.
  - A loop that leaves compiled code often loses: each trip out and back costs
    more than it saves. A task wait that parks ends the turn, and the woken task
    enters the code only to leave at the same call. A block call does not count
    as leaving, as compiled code starts it.
  - The jit copy of the turn loop has the same handlers as the plain copy at
    other addresses, and that alone changed the timings of programs that
    compiled nothing. So a run with no function to compile has no JIT
    (`agc_jit_new` returns NULL), and `make layout-check` guards the layout of
    the plain copy.
- **Trace and tests.** `AGENTICA_VM_TRACE=jit` (or `all`) writes the `skip`,
  `compile`, `memory`, `budget` and exit-count lines. `tests/test_vm_jit.py` and
  `vm/tests/jit_test.c` cover the modes, failures, cancels, native and block
  calls, tail calls and the emitter. `make vm-jit-test` runs the goldens per
  mode, `vm-asmjit-test` the tests and the goldens with AsmJit,
  `vm-jit-self-compile` the self-compile and `test-jit-off` the daily soak
  (their comments in `mk/` say how); the layout check and the workflows are in
  the development skill's `references/ci.md`. `make vm-libfuzz` compares each
  accepted input under `always` and `on` with the interpreter's result, for runs
  that read no clock.
- **AsmJit.** `asmjit_lower.c` analyses the whole function and
  `asmjit_emit.cc` writes it with AsmJit's Compiler, which allocates the machine
  registers: a known number stays in one across jumps and goes to the frame only
  at an exit or where C reads it; every pointer stays in the frame, for the
  collector. For the interpreter this code differs in how it is called, in which
  pcs it can be entered at (any other answers `INTERPRET`) and in tail calls to
  another function (`TAILED`): see the header of `asmjit_emit.cc`. The frame
  stays exact for hand-made bytecode that reads a register before it writes it
  (section 5 of `asmjit_lower.c`).

  `asmjit_emit.cc` records the tags that its own code made or checked and
  compares each operand and jump with that record. A function stays interpreted
  when the two files do not agree, when AsmJit gives an error (lack of memory
  too), or when it would take too much memory (`MOST_NODES`) or time
  (`MOST_JOINS`); the trace says which (`asmjit refused function=F reason=R`).
  The record holds on the paths of compiled code only, and the interpreter may
  come back along another one: so each entry stub and the start of the function
  compare the tags that the code counts on, and answer `INTERPRET` when one
  differs. As in the default generator, a callee's code is read with `ldar`, and
  each call of it comes after an `isb` unless a seal synchronizes every core.
- **Known limits.**
  - Windows on arm64 and 32-bit hosts run the interpreter. On macOS the code
    pages are sealed with plain `mprotect`, which needs a binary without the
    hardened runtime: the release signs it ad hoc, and `tools/release-check.sh`
    fails a binary signed with `--options runtime`.
  - A builtin that is neither leaf, direct nor a block call (output, tasks,
    channels, files) returns to the turn loop and unwinds the native calls below
    it.
  - Until some code is published, only turns that start near a function that may
    get code, and a turn drawn at random, run the jit copy of the turn loop, so
    code that runs only inside turns compiles later. That copy interprets slower
    than the plain copy (it tests the resume pc at each instruction).

### 6.5 Kernels

A kernel is the C of a function marked `@Native(pure)`, compiled ahead of time
(`compiler/aot/`). `vm/agentica_aot.h` is the contract between the compiler and
the VM: saved points, loading, entering, steps, turn cost and give-ups. The user
rules of the cache, `compile -o` and the notices are in `site/content/cli.md`
("Compiled functions"). This section has the rest.

- **Building.** The front end writes the C when it compiles a program
  (`compiler/app/kernels.agc`) and builds it as a native module is built
  (`compiler/io/native_build.agc`), so the key of the library has the C, the
  header (embedded in the binary), the compiler and its flags.
- **Code without a loader.** The code of a library has no relocation, no import
  and no writable data, so it runs at any address. The library has no table with
  pointers: `agentica_aot_fill` writes the table into memory of the VM. The VM
  gives `memchr` in the call record, and the header has its own `memset` and the
  like, for `-ffreestanding -nostdlib`. On Windows only gcc gets those flags:
  the library of another compiler, such as clang, is a usual DLL that links the
  C library.
- **Where the VM finds it.** The front end hands the path over with the program
  (`--aot-library`, which `agentica run` does not take); `run -- F.agcb` looks
  beside the file. It is a file of its own, not a section of the bytecode: a
  `.agcb` runs on any system, a library on one.
- **Loading.** The library has a hash of the code that its kernels are made from
  (their functions and all that these call), with the Agentica version, and a
  key for each kernel that finds its function by name. It has no function
  number, so an edit elsewhere in the program keeps the library, and one that is
  taken never has other code than the bytecode. `vm/aot_library.c` opens the
  library, finds the functions and makes the hash, which reads each function at
  most once; it calls nothing of the library before all of that fits. `vm/aot.c`
  then has the table filled, checks it and keeps the kernels by function index
  (`rt->aot`). Any failure leaves the program as bytecode, with a reason in the
  `aot` trace. No library is taken by the front end, in a session, by a process
  with more rights than its user, with `--aot=off`, any `--deny-*` flag or
  `--sandbox`, or when one scheduler runs on a main thread with less stack than
  `AGC_AOT_STACK` and a bit more.
- **The image.** `FrontEnd.kernel_image(path)` gives the front end the code of a
  library as one block, for a program that will carry its kernels
  (`vm/aot_image.c`, `agc_aot_image` in `vm/services.h`). The system's loader
  maps the library, and `vm/aot_map_*.c` reads the parts from the system's own
  headers in memory; no code reads the file format of a library. Before the
  block are three 32-bit words: its size, and the offsets in it of
  `agentica_aot` and `agentica_aot_fill`.
  - The block starts where the library does and keeps its distances, so it must
    be copied to the start of a page. Between the parts are zeros, and in place
    of what has an address or a path of the machine and no kernel reads: the
    headers (PE, Mach-O), the file header and the dynamic strings (ELF) and the
    debug data (PE). So one library always gives the same bytes.
  - Refused, with the reason in the `Result`: a relocation, an import, writable
    data (zeroed and per-thread data too), a part that cannot be read, another
    contract, a missing symbol, an `agentica_aot_fill` that is not in an
    executable part, more than `AGC_AOT_IMAGE_MAX`. Allowed, as no code uses
    them: the 32 bytes of `.got` and `.got.plt` that GNU ld for ARM reserves,
    the padding of lld, and the empty import table of GNU ld on Windows.
  - `tests/test_aot.py` runs a copy of the image against the library.
- **A program that carries an image** (`vm/carried.h`) gets its kernels from it
  (`agc_aot_open_image` in `vm/aot_library.c`), under the rules of a library
  ("Loading"). The version, the value size, the count and the keys are read from
  the image as data, and the two offsets are checked, before any of its code
  runs. The copy is in pages of its own, from the functions of the JIT's code
  memory (6.4): written, then sealed executable, never both. When the system
  refuses that, or anything else is wrong, the pages are given back and the
  program runs as bytecode; only the `aot` trace says so (`image refused why=`).
- **Entry.** Every place where a kernel can be entered (a call, a tail call, the
  turn after a `Task.pass`) is a reload of the turn loop, and `run_compiled`
  looks for the kernel there, before the JIT's code. A run with a library always
  runs the jit copy of the loop (6.4), also with `--jit off`, where
  `agc_jit_idle` gives it a JIT that compiles nothing: code without kernels is
  interpreted up to 1.4 times slower there. The plain copy does not change.
- **`Bytes.index` and `Bytes.to_i`** have C only with their `unwrap!` as the
  next instruction: the pair gives the `Int`, so no register holds an `Optional`
  or a `Result`. The `unwrap!` of an `Optional` is a call in the bytecode, so
  its C counts the depth and the steps.
- **Other tasks.** With several schedulers `more` also fires the due timers of
  its scheduler and gives the task that waits in its slot to the others, as a
  callback of native code does. When every scheduler is in a kernel, no other
  task runs ("Compiled code" in `docs/grammar/06-semantics.md`); a stop signal
  that nobody subscribed to and `--max-steps` still end it.
- **With the JIT.** A function that has a kernel gets no JIT code
  (`agc_jit_leave_out`), so compiled code leaves at each call of it. That exit
  costs more than a call between two compiled functions: a kernel that does only
  a few steps is slower than its JIT code. When its kernel is dropped, the JIT
  may compile it (`agc_jit_let_in`).
- **Tiny functions.** The VM drops a kernel whose entries cost more than their
  steps won, unless the function would then run in the interpreter, which is
  slower still (`weigh` and `jit_takes` in `vm/aot.c` have the numbers and the
  cases). So a function without a loop, of less than about 20 steps, is still
  slower for its mark when interpreted code calls it.
- **Trace and tests.** `AGENTICA_VM_TRACE=aot` writes whether the library was
  taken, each kernel dropped for too few steps, and at the end the entries,
  passes, give-ups, calls of `more` and the longest time that a kernel held its
  scheduler. `tests/test_vm_aot.py` compares runs with and without a library;
  `AGENTICA_VM_TEST_AOT_STOPS=N` makes kernels ask for steps at every loop head
  and give up at each question in turn.

## 7. Builtins in C

### 7.1 Calling convention

```c
typedef agc_value (*agc_builtin_fn)(agc_vm *vm, agc_value *args, uint32_t span);
```

`span` is the call's span index. Argument `i` is at `span + 1 + i`. A failing
builtin calls `agc_fail` with the span its diagnostic uses (`List.at` uses its
index argument, `Random.int` the call). `args` points into the task's register
array, which moves when it grows. A builtin never keeps `args` across anything
that pushes a frame or grows registers. Resumable builtins copy what they need
into their GC state.

### 7.2 Scope

The C builtins are in `vm/*.c`, with one table per module. The catalog and the
implementation keys are in `compiler/catalog/builtins_<module>.agc`. BDD has no C
builtins: it is written in Agentica (`std/bdd`, `docs/bdd.md`). A channel call
that must wait, and `Task.map`, need the event loop. The event loop, files,
processes, TCP, TLS and every `HttpWire` builtin (the pure helpers, the client
service and the server) build and run on Linux, macOS and Windows, so
`std/http` works on all three.

### 7.3 Builtin safety and streams

- **Int bounds.** Every bounds check on an Int argument uses
  `__builtin_add_overflow` or the form `x < 0 || x > n - y`. A negative
  `int64_t` is never converted to `size_t` before the check.
- **No value-driven C recursion.** Printers, equality on nested data and every
  JSON operation walk values with an explicit `GC_MALLOC`'d stack. Recursion is
  fine only when its depth is bounded by a constant or by `log n` (HAMT levels,
  merge sort).
- **Strings to the OS.** `agc_cstr` copies a String into `malloc` memory with a
  NUL and returns NULL on an embedded NUL. It is the only way a String reaches
  an OS or library call. File paths go through the same copy after the checks in
  2.8.
- **Sorting.** `List.sort` and `sort_by` are stable merge sorts with `order<?`:
  strings by code point, numbers by `<`, NaN last. `order<?` is a strict weak
  order, so any stable sort gives the same result. `sort_by` is a bottom-up
  merge over item indexes (no recursion). Keys of mixed types are
  `RUNTIME-INTERNAL`.
- **Streams.** stdin is one buffered reader over `read(0)`, shared by `gets`,
  `read`, `read_bytes` and `eof?`. It lives in `vm/input.c`, the only code that
  reads stdin. The buffer starts at 64 KiB and doubles through `agc_size_mul`,
  so a long line is bounded only by memory. A buffer above 1 MiB is dropped for
  a fresh one once it is empty. Each blocking read runs as a thread-pool job
  that parks only the reading task (10.2.2). A failed read is `RUNTIME-INTERNAL`
  for `gets`, `read` and `eof?`, and an error value for `read_bytes`. Reading
  charges no steps, so `--max-steps` does not bound a single read; only memory
  does (6.3). `IO.flush` fails like a write. Output uses C stdio. On Windows the
  three streams are in binary mode.
- A VM run without `vm/agentica.c` (the C tests and the fuzzer) has an empty
  stdin and no arguments.

### 7.4 Random

- The VM has its own generator. Seeded sequences are the VM's own, so the
  fixtures print only what does not depend on the numbers.
- The generator is xoshiro256** (Blackman and Vigna, public domain). Its four
  state words are filled by four splitmix64 outputs from the seed
  (`vm/random.c`).
- Each task has its own generator state. The main task is seeded from `--seed`.
  A spawned task gets its generator from its parent at spawn time (a splitmix64
  split of one parent draw). Every spawn takes exactly one draw from the parent,
  whether or not the child uses `Random`. So adding or removing a spawn changes
  the parent's later values in a seeded run.
- `Random.float` is `(next >> 11) * 2^-53`. It is in `[0, 1)` and can be exactly
  `0.0`, so a fixture must not rely on `x > 0.0`.
- `Random.int(low, high)` uses `size = high - low + 1` in unsigned 64-bit
  arithmetic, where 0 means the full Int range (one draw as is). Otherwise it
  uses the threshold method: draws below `2^64 mod size` are rejected, and
  `draw % size` is kept. The result is unbiased. `low > high` fails with
  `RUNTIME-INVALID-RANGE` at the call, and draws nothing.
- `--seed N` takes 0 to 2147483647 on `agentica run`, and `agentica --seed N`
  passes it through. Without a seed the VM takes 8 bytes from the same OS
  entropy as the map hash key. If every source fails, it uses the wall clock.
  Either way it keeps the low 31 bits, so the seed is in the range of `--seed`:
  `Random.seed` returns it (`rt->seed`, one per run), and `--seed` with that
  number gives the same random numbers.
  `agc_vm_init` seeds with 0, so the C tests and the fuzzer are deterministic.
