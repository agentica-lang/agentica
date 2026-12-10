## 3. IR

The lowerer (`compiler/lower/lowering.agc`) turns the checked program into IR.
Each stage returns data or one diagnostic.

### 3.1 Types from the checker

The checker records the type of every expression in a table. The lowerer needs
it for field indexes, for `LIST_GET` or `MAP_GET`, for typed arithmetic and for
unary minus. Each typed op still checks its tags at run time (4.2).

### 3.2 Structures

The IR is data, defined in `compiler/lower/ir.agc`; `--dump-ir` prints it.

- `body` is a flat list of `Instr`; a label is an `Instr` with op `label`.
- Slots are the VM registers, numbered per function: parameters `0..p-1`,
  captures `p..p+c-1`, then locals and temporaries. Temporaries follow a stack
  discipline, so a call's arguments are the highest live slots (4.3).
- A `StructDef` holds its field types only when every field is decodable.
  Only `JSON.decode` and `JSON.schema` read them.
- Each instruction has a list of spans: the span its diagnostic uses (operator
  for arithmetic, index expression for indexing, call span for calls). A merged
  `step` and `call-builtin` have several (4.1).

### 3.3 Lowering rules

`compiler/lower/` has the rule of each form. The ones with a reason that the
code does not show:

- Every statement and expression is a `step` with its node span, then its code.
  Patterns, `if` branches and the string parts of an interpolation charge none.
- `a > b` is `lt b a` and `a >= b` is `le b a`; NaN stays false.
- `-` over the literal 2^63 is `const INT64_MIN` (two `step`s, as for any unary
  minus).
- `for x in a..b` builds no `Range`: a counter and a `last`, with the test
  before the body. `...` uses `last = b - 1`. The loop compares `i` with `last`
  and only then adds 1, so a range ending at the largest Int never overflows.
  The loop top is a `step` with the `for` span, one per iteration. `for x in r`
  (a `Range` value) and `for x in s` (a `Set`, through `Set.to_a`) read the
  iterable once, so assigning it in the body does not change the loop.
- `for x in xs` moves the iterable into a hidden slot (a `move`, even for a
  local, since the body may assign it), with a hidden index and length. The
  backward jump lands on a `STEP`; an empty body charges nothing.
- A builtin call is `call-builtin` (the higher-order `List` functions too, 4.3).
  A user function is `call`, or `tail-call` when it is the direct value of a
  `return` wherever that is (branches, `case` arms, loop bodies). Builtin
  calls, `return 1 + f(n)` and `return try f(...)` are not tail calls. Tail
  calls carry the same `step`s as calls, so step counts do not change.
- Struct fields are evaluated in written order straight into their declared
  slots. `v.with(f: x)` evaluates the receiver once, before the values, into a
  window followed by the new values in field order; one `struct-with`
  instruction copies the receiver and overwrites those fields.
- A list literal longer than 255 elements is built in chunks joined with
  `List.concat`; a longer map literal is extended with `Map.put`. A literal
  needs at most 256 slots (list) or 511 (map) beside its elements. A list
  literal nested `d` levels deep needs about `d` registers, so nesting beyond
  about 65,000 levels is `BYTECODE-LIMIT`; lowering stays linear in the depth.
- `case` evaluates the scrutinee once. Each arm tests (`const` + `same` for
  literals, `is-variant`, `is-ok`), jumps to the next arm on failure, then binds
  the payload (`_` skipped). An Int literal outside 64 bits can never match, so
  its test is a plain `jump`. A Result binding reads `result-value` (the value
  or the message).
- A `case` with 3 or more variant arms (`TABLE_ARMS`, not Result) starts with
  `jump-variant`: one `jump` per variant from the lowest to the highest one the
  arms name, each to the first arm that can match it, past that arm's tag
  test, and a variant outside them goes to the first arm that can match any
  value. Past its tag test an arm knows the variant, so a failed nested
  pattern or guard jumps to the next arm that can match it. An arm that is
  not a single variant pattern (`_`, a literal, a Result pattern, any
  or-pattern, even of plain variants) fails to the next arm in order, so every
  variant arm after it keeps its tag test.
- The checker makes every `case` exhaustive, but unless its last arm is `_`
  with no guard, a failed test of the last arm jumps to `no-match` on the
  scrutinee, out of line after the function's code (with a `return` after
  it): a checker bug fails there instead of going on with a stale register,
  and the arms run no extra instruction.
- `try` is `try dst src`: on an error, return that Result from the function (the
  block, inside a block). A `try` that the checker found in the block of a
  `Lazy` method (`Checked.step_tries`) is `try-step dst src`.
- `Result.Ok(x)` and `Result.Err(m)` are `ok` and `error` calls after parsing.
- An interpolation is the first part into the target and each later part into
  the next slot, then `concat`; a part that is not a String is followed by
  `to-text`. `.to_s` follows the checker's resolution: the receiver for String,
  `String.from_int` or `String.from_float` for Int and Float, a one-part
  interpolation otherwise.
- `JSON.decode(s, T)` and `JSON.schema(T)`: the type argument is charged one
  step and lowers to a String constant with the struct's linked name
  (`@2::User` when imported); the builtin finds the struct by that name in the
  Types section. The checker rejects a target that is not decodable
  (`CHECK-NOT-DECODABLE`).
- Assignment to an existing local is lowered into a temporary. When the last
  instruction wrote that temporary, is one of `DESTINATION_OPS`
  (`lower_state.agc`: it reads every operand before it writes R[a]) and no
  label follows it, that instruction writes the local instead. Otherwise a
  `move` follows: lowering straight into the local would let `x = y and x` read
  the new `x`, and there a label comes last. A new local is lowered straight
  into its slot. A call whose result goes into the last register taken (a new
  local, an argument) starts its window at that register.
- `RUNTIME-INDEX-OUT-OF-RANGE` and `RUNTIME-KEY-NOT-FOUND` point at the index
  expression's span.

The builtin record types (`File.Info`, `HttpWire.Header`, `HttpWire.Request`,
`HttpWire.Response`, `HttpWire.ClientOptions`, `HttpWire.ServerOptions`,
`Process.Output`, `LogRegistry.Event`, `StructMember`) join the struct table
only when the program names them or a checked type mentions them. Then they
lower like user structs.

### 3.4 Closure conversion

- A block becomes an IR function named `block@file:line:col`, a lambda
  `lambda@file:line:col` (the source file name without its directory). Block
  functions follow the declared functions, in the order the lowerer meets them.
  Its parameters are the block parameters.
- Its captures are the names used by a `name-ref` anywhere in its body (nested
  blocks included) that are visible where the block is created, in
  first-appearance order. This is enough because a block can only read captured
  variables (`CHECK-CAPTURED-ASSIGNMENT`) and no name may shadow a visible one
  (`CHECK-SHADOWED-NAME`).
- At creation the captured values go into consecutive slots and `closure` copies
  them into the function value. This is a snapshot: a later assignment to the
  outer local does not reach the block.
- At a call, the VM copies the captures into the callee's capture slots.
- A block returns the value of its final expression statement, or Void. `try`
  inside a block returns from the block.
- `break` and `next` never cross a function or block (`CHECK-LOOP-CONTROL`), so
  they are plain jumps.

### 3.5 Lowering diagnostics

The lowerer and the emitter never raise. Their codes have their own prefixes,
so they cannot clash with the language codes.

- `LOWER-UNSUPPORTED`: a form or a type the lowerer does not handle yet
  (`vm_type?` in `compiler/lower/lower_state.agc`), at the first such node's
  span. A builtin call lowers only when its implementation key is in
  `VM_BUILTINS` (`compiler/lower/lower_tables.agc`); that list covers every
  catalog key.
- `LOWER-INTERNAL`: a failed internal assumption in the lowerer (a bug), at the
  program span.
- `BYTECODE-LIMIT`: a function needs more than 65535 registers, or the program
  has more than 65535 structs or variants (4.4).
- `BYTECODE-INTERNAL`: an impossible IR reaches the writer (a bug), at the
  program span.

`agentica compile` and `--dump-ir` print them like other diagnostics and exit 1.

## 4. Bytecode

### 4.1 Machine model

A register machine. Each function declares its register count. Locals and
temporaries are registers, so the IR's slots become registers one for one. Each
instruction is 8 bytes:

```c
typedef struct { uint16_t op, a, b, c; } agc_instr;   /* bx = b | (uint32_t)c << 16 */
```

`bx` is a 32-bit index. A parallel `uint32_t` array gives each instruction one
span index `s`. An instruction that needs several spans (`STEP n`,
`CALL_BUILTIN`) uses the entries `s, s+1, ...` after it.

### 4.2 Instruction set

The opcode table, with each opcode's operands, encoding and meaning, is in
[§18](18-bytecode-format.md#184-instructions). Each instruction reads values
through checked accessors (5.2). A wrong tag is `RUNTIME-INTERNAL`, never
undefined behavior.

There are 62 opcodes. Everything else, including `ok`, `error`, `puts` and every
module function, is a builtin. Opcode numbers are positions in one list shared
by `OPCODES` in `compiler/bytecode/bytecode_tables.agc` and `agc_opcode` in
`vm/value.h`. New opcodes are appended at the end; that does not bump the
format version, and an older VM rejects the opcode as unknown.

Fused opcodes. After it has checked a file, the loader rewrites a `STEP` whose
next instruction is `MOVE`, `CONST`, `FIELD`, `LIST_GET`, `IS_VARIANT`,
`GLOBAL`, `ADD_I`, `SUB_I`, `MUL_I`, `LT_I` or `RETURN` into a fused opcode
(`agc_fused_opcode` in `vm/value.h`, numbered from `AGC_OP_COUNT`) and leaves
the next instruction in place. The fused opcode is that `STEP` (same charge,
stop, span and yield, before the next instruction runs), then the next
instruction without a second dispatch. A jump to the next instruction, or a
resume after the yield, runs it alone. Before it fuses the `STEP`s, the loader
also fuses a `CONST` whose next instruction is an arithmetic or comparison one
(`ADD_I` to `MOD_I`, `LT_I`, `LE_I`, `EQ`, `NE`); it still writes the constant's
register, and the next instruction keeps its checks, error and span. Steps and
stop points do not change, no file holds a fused opcode (the loader rejects one
as unknown), and the profile (§9) runs fused opcodes as the plain ones, so its
counts are those of the file's opcodes.

Details that code and tests rely on:

- `EQ` and `NE` accept pairs of Int, Float, UInt64, Float32, Bool, Nil, String
  or Range (ranges by start, end and kind). Other pairs are `RUNTIME-INTERNAL`.
  The checker allows `==` only on those types, so lists, maps, structs, enums
  and Results never reach `EQ` or `SAME`.
- `SAME` is false when the tags differ. Float compares by `eqv?`, so `-0.0` does
  not match `0.0` and NaN matches NaN.
- `LIST_GET` checks `0 <= i < len` on the int64 before using it.
- `MAP` puts its `c <= 255` pairs in order with the rule of `Map.put`: a
  repeated key keeps its first position and takes the last value. A key that is
  not Int or String (only in a hand-made file) is `RUNTIME-INTERNAL`.
- A nullary `ENUM` returns the variant's shared value. `IS_VARIANT` compares the
  global variant id, which is unique per enum declaration.
- `FIELD` and `PAYLOAD` read item `c` of the value's own `n`. Past it is
  `RUNTIME-INTERNAL`.
- `STRUCT_WITH`: the receiver must be the struct type that update entry `c`
  names, with the field count of that type's table entry (a hand-made file may
  put another value there); anything else is `RUNTIME-INTERNAL` (5.2). The
  loader has checked every field index of the entry, so the writes need no
  bounds test. The copy is linear in the field count, so the instruction
  charges `n * sizeof(agc_value)` bytes of cost, like `CONCAT`.
- `GLOBAL` and `GLOBAL_SET` index the Globals table; the loader has checked
  `bx` against the slot count. A slot starts as zeroed memory, which is tag 0,
  `AGC_T_VOID`. No module constant has type `Void`, so tag 0 means "never set",
  and `GLOBAL` of such a slot is `RUNTIME-INTERNAL` (only a hand-made file can
  do it, or a `GLOBAL_SET` of a `Void`, which unsets the slot again). Neither
  instruction charges cost beyond the `STEP`s of its function. `GLOBAL_SET` is
  the only instruction that writes to the loaded program; the loader's Globals
  rules (§8) make each one run at most once, before `main`, and
  `10-io-multicore.md` §10.2.3 says why that makes the table safe to share.
- An error in `TRY` returns from the frame like `RETURN`. An error in a `TRY` of
  the entry function is `RUNTIME-INTERNAL` (the checker allows `try` only in
  functions that return Result).
- `CALL_VALUE` checks that `R[a]` is a function value whose function takes
  exactly `b` parameters and has as many captures as the value holds.

### 4.3 Calls, call windows and resumable builtins

- `CALL a bx` starts the callee's frame at the caller's `R[a]`, so the arguments
  are already its parameters. The result lands in `R[a]`. `CALL_VALUE` does the
  same one register higher and checks the parameter count at run time; a
  closure's captures follow the parameters. The lowerer keeps call windows at
  the top of the live registers. A corrupt file that breaks this mixes up values
  but stays memory safe.
- `TAIL_CALL a bx` replaces the current frame. It grows the registers if the
  callee needs more, moves the arguments down to the frame's base and jumps to
  the callee. The callee's `RETURN` writes the result register of the `CALL`
  that made the frame. `CALL`, `RETURN` and `TAIL_CALL` charge no steps. The
  lowering puts the same `step`s before a tail call as before a call, so step
  counts do not change.
- `List.map`, `filter`, `reduce`, `each`, `any?`, `all?` and `sort_by` are
  resumable builtins. `CALL_BUILTIN` pushes a native frame whose state lives in
  a GC object that bytecode cannot reach. The interpreter pushes each callback
  as a normal frame and resumes the native frame when the callback returns. No
  builtin calls the interpreter from C, so a task can block inside a callback.
  Iteration is bounded by the list length. `sort_by` collects all keys first,
  then sorts.
- `File.each_line` is a resumable builtin that also parks between callbacks (a
  stepper). `CALL_BUILTIN` runs the builtin function, which checks its arguments
  and installs a step function on the task; the interpreter then pushes a native
  frame. Each time that frame runs, the step function says what comes next: call
  the block with a String, park the task while a read or the close runs, or end
  with the Result. No C code calls the interpreter. A native frame on top of the
  call stack is resumed at the start of the task's next turn. Each block call
  costs one step and the turn cost of the bytes read.
- The terminals of `Lazy` (`to_a`, `each`, `reduce`, `find`; `vm/lazy.c`) are
  steppers with no block of their own: each call names its function
  (`AGC_STEP_CALL`, `AGC_STEP_CALL2`). Each item that enters the first stage
  costs one step (`agc_step_turn`), and the work of the stages is charged as
  turn cost (`agc_charge`). When the step count or the turn cost ends the turn,
  the step returns `AGC_STEP_YIELD`: the native frame stays on the stack and
  runs again at the task's next turn, so `--max-steps`, other tasks and a cancel
  reach a pipeline that calls no block. These steps run without `rt->sync`
  (`agc_stepper.unlocked`): they touch only the run of the calling task. Over
  `File.foreach` or `ch.lazy` they take it only around the line reader and
  `agc_channel_receive`, which may park inside that section; the step then
  returns `AGC_STEP_WAIT` with the lock dropped, and the file is closed before
  every `AGC_STEP_END`. A callback that returns through a failed `TRY_STEP`
  sets `escaped` on the stepper; the terminal clears it and ends with that
  error.
- `Range.each`, `Int.times`, `Int.upto` and `Int.downto` are counting native
  frames. Before each callback they charge one step at the call span, the same
  check as `STEP`. They stop by comparing with the last value before adding, so
  counting up to the largest Int never overflows, and memory stays O(1).
- Native frames do not count toward call depth (6.1).

### 4.4 Steps

The emitter merges adjacent `step`s with no label between them into one
`STEP n`, and splits runs above 65535 because the count is 16 bits. Struct and
variant ids are 16-bit operands too, so more than 65535 of either is
`BYTECODE-LIMIT`. Any change to charge points is allowed if every loop and
recursion still charges at least one step per round, so a runaway program still
stops with `RUNTIME-STEP-LIMIT`.

### 4.5 Builtin imports

The file lists the builtins it uses as `(key, arity)`. The key is the
implementation key in `compiler/catalog/builtins_<module>.agc`, not the written
name: `puts` and `IO.puts` both import `"puts"`. Overloads such as `Map.get` and
`ok` are separate entries by arity. The loader resolves each pair against the C
table and rejects unknown pairs. The only internal helper builtins are the
prelude-only ones: `__fail_arg(code, index, message)` (4.7) and the `__lazy_*`
builtins of `Lazy`. Their names start with `__`, no program can call them (the
checker knows them only in the files of the prelude), and the loader rejects a
call to one from a function that has no prelude flag. `List.concat`, which the
lowerer emits for long list literals, is the catalog builtin of that name.

### 4.6 File format

The layout of the file, the versions and how a reader checks them, and the
fields of every section are in [§18](18-bytecode-format.md). The C loader is
the only reader that this repository ships.

### 4.7 The prelude

The compiler prelude (see the development skill's `references/stages.md`) is
Agentica code that the compiler adds to a program: the bodies of `List.find`,
`List.group_by` and the other prelude methods. Its functions are ordinary
functions, with differences that make an error inside them read as an error at
the call in the program.

- **The flag.** The Functions section gives each function a `u32` prelude flag,
  0 or 1; any other value is a rejected file. The flag is 1 for the functions
  whose source is a prelude file. The name of such a source starts with
  `<prelude>/` (`<prelude>/list.agc`) and it has no text; every span in its
  functions is the single span `1:1-1:1`. The VM never prints it.
- **Argument spans.** The compiler emits a call of a prelude function as a
  `CALL` with the spans of its arguments right after the span of the call:
  argument `i` has span `s + 1 + i` when the call has span `s`. The loader
  requires `s .. s + params` to be in range for a `CALL` of a function with the
  flag. A call of a prelude function is never a `TAIL_CALL`, so the frame of the
  caller stays on the stack, and `CALL_VALUE` has no argument spans.
- **The error span.** A runtime error raised while a prelude frame runs is
  reported at the call in the program. Take the innermost run of consecutive
  prelude frames (the frame of a native function that a prelude function
  calls is transparent). The error is at the span of the `CALL` in the caller
  of the outermost frame of that run. When the error names an argument
  (`__fail_arg(code, index, message)` and the builtins that fail at an
  argument) and that call carries argument spans, the span is the one of that
  argument; otherwise it is the span of the call. If no frame of the program is
  below the run (a flagged `main`), the static span of the instruction is used.
  Frames with the flag are left out of stack traces (plain, `--ai` and
  `--json`), so a block called by a prelude function shows next the frame of
  the program that called the prelude.
- **`__fail_arg`.** `__fail_arg(code: String, index: Int, message: String)` ends
  the run with a diagnostic of that code and message at argument `index` of the
  call of the prelude function. The code must be `RUNTIME-` followed by upper
  case letters, digits and `-` (at most 64 bytes); any other code is
  `RUNTIME-INTERNAL`. It is a prelude-only builtin, like `__lazy_*`: the loader
  rejects a `CALL_BUILTIN` of it, or of any builtin whose name starts with `__`,
  from a function without the flag.
- **Cost.** The steps of a prelude function are steps of the program: the
  budget (`--max-steps`) is the caller's. A step limit reached inside a prelude
  function is `RUNTIME-STEP-LIMIT` at the call in the program.

The loader cannot tell a `CALL` that carries argument spans from one that does
not, so it checks only the range above.
