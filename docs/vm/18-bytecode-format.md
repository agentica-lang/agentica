## 18. The `.agcb` bytecode format

The format of a compiled program, written so that a second VM (WASI, a
microcontroller) can be built from this file and the goldens, without reading
the C VM. The reader is `vm/loader.c`, the writer is
`compiler/bytecode/bytecode_writer.agc`, and the opcode numbers are
`agc_opcode` in `vm/value.h`. Where this file and the code differ, the code is
right and this file is a bug.

Other homes, which this file does not repeat:

- How the compiler makes the bytecode: [§3 and §4.1](03-ir-and-bytecode.md).
- The memory and safety rules of the loader beyond one field: [§8](
  08-loader-and-cli.md#8-loader-safety).
- Values, steps, numbers, text forms, diagnostics, JSON: [§2](
  02-reference-behavior.md) and [§5](05-values-execution-builtins.md).
- Tasks, channels, timers and the scheduler: [§10.2](10-io-scheduler.md).
- The prelude (functions with a flag and argument spans): [§4.7](
  03-ir-and-bytecode.md).

### 18.1 Versioning

A file carries two versions in its header (18.3):

- **The format version**, a `u32`. It is `AGC_FORMAT_VERSION` in `vm/value.h`
  and `FORMAT_VERSION` in `compiler/bytecode/bytecode_tables.agc`; a test
  (`tests/test_frontend_bytecode.py`) pins the writer's value. It is 6.
- **The Agentica version**, a `str`: the one line of the `VERSION` file. The
  Makefile gives it to the C VM as `AGC_VERSION`, and the front end writes it
  from its own settings.

A reader accepts a file only when both match its own, byte for byte (the
Agentica version includes a pre-release suffix such as `-beta.1`). The only
exception is the front end that the binary carries or loads with
`--front-end`: its Agentica version may differ, and its format version must
still match.

A reader that finds another value rejects the file before it reads anything
else. The C VM says `unsupported format version` or `built for another Agentica
version`, and the CLI prints `agentica run: invalid bytecode: <reason>` and
exits 2.

When each changes:

```text
change                                          format   Agentica version
a layout change (section, field, integer or
  string encoding)                              bump     follows the release
an opcode's encoding or meaning                 bump     follows the release
a builtin's meaning, or a (key, arity) pair
  removed                                       none     follows the release
a new opcode, constant kind or type kind,
  appended                                      none     follows the release
a new optional last section, written only
  when a program needs it                       none     follows the release
```

The rows with "none" work because an older reader rejects the new thing as
unknown (an unknown opcode, constant kind or type kind, an unknown builtin, or
trailing bytes), and the bytes of other programs do not change. A builtin is
named in the file by `(key, arity)` (18.5), not by a number, so there is no
builtin id to renumber. The exact match of the Agentica version is what ties a
file to the builtins of its release.

The C loader has no compatibility shims. A second VM is built for one
Agentica version and one format version, and must check both as above.

### 18.2 Conventions

- All integers are little-endian. `u8`, `u16` and `u32` have their size;
  `u64` is 8 bytes; an `i64` and a `f64` are written as the `u64` of the same
  bits.
- `str` is a `u32` byte length and that many bytes of UTF-8 with no
  terminator. The reader rejects invalid UTF-8 and surrogates. Character counts
  are computed from the bytes, never read.
- A table is a `u32` count and then the entries. Before it allocates, the
  reader checks that `count * minimum entry size` fits in the bytes left, else
  `<what> count exceeds the file`. The minimum sizes are in the tables below.
- Every index in a table field is checked against the table it names, and
  every instruction operand against the real table size, except `FIELD` and
  `PAYLOAD`, whose `c` is checked against the largest field count or arity of
  the file and then at run time (18.4.3). Every reject is an
  `invalid bytecode` error (exit 2), and no program code runs before the whole
  file is checked.
- Limits: a file is at most 256 MiB (`AGC_MAX_FILE_BYTES`). The loader has a
  memory budget of 4 times the file length plus 1 MiB, charged by each
  allocation, and rejects a file that needs more (`file needs too much memory`).
- An index that `u16` operands cannot hold (more than 65,535 structs or
  variants) is refused by the writer (`BYTECODE-LIMIT`).

### 18.3 File layout

The sections come in this fixed order. A count is a `u32` unless said
otherwise. "Min" is the entry size used for the count check.

```text
 1  Header            magic AGCB (4 bytes), u32 format version,
                      str Agentica version
 2  Sources           count (min 8); each: str name, str text
 3  Spans             count (min 20); each: five u32: source, start line,
                      start column, end line, end column
 4  Constants         count (min 1); each: u8 kind and its payload
 5  Structs           count (min 8); each: str name, u32 field count
                      (min 4 each), that many str field names
 6  Types             type count (min 1), the types (18.3.2), then the
                      decodable struct records
 7  Enums             count (min 8); each: str name, u32 variant count
                      (min 8 each), each variant: str name, u32 arity
 8  Updates           count (min 8); each: u32 struct, u32 field count k
                      (min 4 each), k u32 field indexes
 9  Globals           u32 slot count (no entries)
10  Builtins          count (min 8); each: str key, u32 arity
11  Functions         count (min 36); each as in 18.3.3
12  Entry             u32 function index
13  Decodable enums   optional, 18.3.4
14  Struct instances  optional, 18.3.4
15  Field defaults    optional, 18.3.4
```

The reader checks each field as it reads it, with these rules.

**Header.** The magic is exactly `AGCB`. The two versions as in 18.1.

**Sources.** The name is the path from the folder of the entry file (`main.agc`,
`lib/util.agc`, `../x.agc`), `std/NAME.agc` for a standard module (a user file
in a `std/` folder is `./std/NAME.agc`), `<prelude>/NAME.agc` for the prelude,
or `pkg/NAME@VERSION/...` for a fetched package; never an absolute path. The VM
prints it in diagnostics. The text is the whole source. A prelude source has an
empty text. The loader marks a source as library code when its name starts with
`std/`, `<prelude>/` or `pkg/` (except a `pkg/` folder whose label ends in
`@workspace` or `@path`); this matters only to `--coverage`. `--source-root DIR`
puts `DIR/` before the relative names that do not start with `std/` after the
load ([§9](08-loader-and-cli.md#9-cli-and-packaging)); the file keeps the names
as written. Each source's text is split on LF to find its lines, and the length
of each line is counted in characters.

**Spans.** At least one span (span 0 is the program span). Each: the source
index is in range; start and end lines are from 1 to the source's line count;
each column is from 1 to the line's length in characters plus 1; the start is
not after the end.

**Constants.** The kinds and payloads are in 18.3.1.

**Structs.** Field count at most 65,535. The index of a struct is its position;
`STRUCT` and `FIELD` use it.

**Enums.** Arity at most 65,535. Variants are numbered globally in file order,
over all enums: the first variant of the first enum is 0. `IS_VARIANT`,
`ENUM` and `JUMP_VARIANT` use these global numbers. The total fits in a `u32`.

The loader looks for three builtin enums by their display name and shape, and
only these shapes are accepted:

- `JSON.Field`: variants `Absent`, `Null` (arity 0) and `Value` (arity 1), at
  most once. An enum named `JsonField` is an ordinary enum.
- `JSON.Node`: variants `Null` (0), then `Bool`, `Int`, `BigInt`, `Float`,
  `String`, `Array`, `Object` (each 1), at most once.
- `Optional`: variants `None` (0) and `Some` (1), at most once. An enum named
  `Optional` of another shape is an ordinary enum.

**Updates.** The struct index is in range, k is from 1 to the struct's field
count, and the field indexes are strictly increasing and below the field count.
`STRUCT_WITH` names an entry by its position.

**Globals.** The count is at most 65,535. The slots are not in the file: the
reader makes that many slots, all in the "never set" state (tag Void).

**Builtins.** Each `(key, arity)` must exist in the VM's table, else
`unknown builtin`. The same pair may appear twice; nothing checks it. The key
is the implementation key of the compiler catalog, such as `puts` or
`String.from_int`, not the name the program wrote (18.5).

**Entry.** The index is in range, and the function has no parameters and no
captures.

#### 18.3.1 Constants

Each constant is a `u8` kind and its payload:

| Kind | Meaning | Payload |
|---|---|---|
| 0 | Void | none |
| 1 | Nil | none |
| 2 | false | none |
| 3 | true | none |
| 4 | Int | `i64` |
| 5 | Float | `f64` bits |
| 6 | String | `str` (valid UTF-8) |
| 7 | Bytes | `u32` length and the bytes, any content |
| 8 | UInt64 | the 64 bits as a `u64` |
| 9 | Float32 | `str` of decimal text |

Any other kind is rejected. A Float32 is the text
`[-]digits[.digits][(e|E)[+-]digits]` (digits needed before and after the dot
and after `e`), rounded once to the nearest binary32 with ties to even, in
exact integer arithmetic (`agc_read_float32` in `vm/value.c`); other text, or
a value past the largest Float32, is rejected. A Float constant may be any bit
pattern, NaN included.

#### 18.3.2 Types

The type count is at most 65,535. Each type is a `u8` kind and, for the kinds
marked, a `u32` operand:

| Kind | Type | Operand |
|---|---|---|
| 0 | Int | none |
| 1 | Float | none |
| 2 | Bool | none |
| 3 | String | none |
| 4 | List | item type |
| 5 | Map with String keys | value type |
| 6 | Struct | struct index |
| 7 | `JSON.Field` | payload type |
| 8 | `Optional` | payload type |
| 9 | Enum | enum index |
| 10 | Struct instance | index in the Struct instances section |
| 11 to 17 | Int8, Int16, Int32, UInt8, UInt16, UInt32, UInt64 | none |
| 18 | Float32 | none |
| 19 | Bytes | none |
| 20 | Nil | none |
| 21 | Map with Int keys | value type |

An unknown kind is rejected. For kinds 4, 5, 7, 8 and 21 the operand must be an
earlier type, so a type refers only backwards, and the nesting of such types is
at most 1,024 (`MAX_TYPE_DEPTH`). A Struct operand is checked against the struct
count at once; an Enum operand and a Struct instance operand are checked when
their sections have been read. So only structs, enums and
instances can make a cycle.

Types are used only by typed JSON (`JSON.decode`, `JSON.schema`) and
`Term.decode`; no opcode reads them. A VM without these builtins must still
parse the section to find the next one.

After the types comes the **decodable struct records**: a `u32` count (min 8),
and for each record a `u32` struct index (strictly increasing, in range), the
`str` linked name, and one `u32` type index for each field of that struct (each
in range). A linked name with a `[` (`List[@2::Point]`) stands for a root that
is a List or Map; the struct then has exactly one field. Two structs may not
share a linked name, and two decodable enums may not (checked as each section is
read). The check across structs, enums and instances runs only when the Struct
instances section is present (`check_json_names`). A type of kind 6 must name a
struct that has a record (`type names a struct without field types`). A type of
kind 9 needs the record of its enum in the Decodable enums section (`type names
an enum without payload types`). A type of kind 7 needs the `JSON.Field` enum,
and one of kind 8 needs the `Optional` enum. Kinds 19 to 21 are for
`Term.decode` alone: `JSON.decode` fails on them.

#### 18.3.3 A function

```text
str  name
u32  params
u32  captures
u32  registers
u32  span            index in the Spans table, the span of the function
u32  prelude flag    0 or 1
u32  n               instruction count (min 12 bytes each)
n x  instruction     8 bytes: u16 op, u16 a, u16 b, u16 c
n x  u32 span index  one per instruction
```

The reader checks: `1 <= registers <= 65535`, `params + captures <=
registers`, the span in range, the flag is 0 or 1, `n >= 1`. Each instruction's
span index is in range. The function's registers are `R[0 .. registers-1]`:
parameters first, then captures, then locals and temporaries. The per
instruction rules are in 18.4.

The function table has at least one function. The function that the entry names
is `main`, or `<start>` in a file with module constants (Globals count above
0), which sets the globals and tail-calls `main`.

#### 18.3.4 The optional last sections

After the Entry, the reader looks at the bytes left. With 4 or more bytes left
it reads the Decodable enums section; then, with 4 or more left, the Struct
instances section; then, with 4 or more left, the Field defaults section. Any
bytes left after that, and fewer than 4 bytes at any point, are `trailing
bytes`. So a section can only be present when the ones before it are (an empty
one is written then).

- **Decodable enums:** `u32` count (min 8; 0 is accepted only when more bytes
  follow). Each: `u32` enum index (strictly increasing, in range), the `str`
  linked name, and one `u32` type index (in range) for each payload item of the
  enum's variants, in order.
- **Struct instances:** `u32` count (min 8; 0 only when the Field defaults
  follow). Each: `u32` struct index (in range), the `str` linked name (no other
  record has it), and one `u32` type index for each field of the struct.
- **Field defaults:** `u32` count, at least 1 (min 16). Each: `u32` struct,
  `u32` field, `u32` kind, `u32` number, in strictly increasing (struct, field)
  order. Kinds: 1 the constant of that index, 2 an empty List, 3 an empty Map
  (number 0 for both), 4 the variant of that number, which has arity 0. The
  default must fit the field's type in the struct record and in every instance
  of the struct (an Int in range for a narrow integer type; an exact tag
  otherwise), and the struct must be one `JSON.decode` can build.

The writer emits them only when needed: Decodable enums when a program uses a
type name as a value (`JSON.decode(text, T)`) and an enum is reachable from it;
Struct instances when a generic struct instance is decodable; Field defaults
when a struct that `JSON.decode` can build has a field with a default. A field
of type `Optional` or `JSON.Field` never has a default record, since a missing
key already has a value.

A VM that does not implement typed JSON parses these sections and keeps
nothing from them.

### 18.4 Instructions

#### 18.4.1 Encoding

An instruction is 4 `u16` words, `op a b c`. Some opcodes read `b` and `c` as
one 32-bit operand, `bx = b | c << 16`. A jump target and a function,
constant, builtin or global index is a `bx`. A jump target is the index of an
instruction in the same function (not a byte offset and not relative).

Each instruction has one span index. An instruction that charges or reports
at several places uses the spans after its own:

- `STEP n` uses spans `s .. s+n-1`.
- `CALL_BUILTIN` with arity `k` uses spans `s .. s+k` (the call, then each
  argument).
- `CALL` of a function with the prelude flag and `params` parameters uses spans
  `s .. s+params` ([§4.7](03-ir-and-bytecode.md#47-the-prelude)).

A failing instruction reports its own span `s`, except `STEP` (18.4.4). The
loader does not check that the operands an opcode does not use are zero.

A **window** is a run of registers `R[x .. x+n-1]`. The loader checks that `x`
is below `registers` even when `n` is 0, and that `x + n <= registers`.

#### 18.4.2 The opcode table

`R[x]` is a register, `K[x]` a constant, `G[x]` a global slot. "Window" is as
above. The number is the value of `op`. All register operands are below
`registers` and windows fit; the other checks of the loader are listed after
the table.

```text
num  opcode         operands  meaning
  0  MOVE           a b       R[a] = R[b]
  1  CONST          a bx      R[a] = K[bx]
  2  STEP           a         charge a steps (18.4.4)
  3  ADD_I          a b c     R[a] = R[b] + R[c], Int
  4  SUB_I          a b c     R[a] = R[b] - R[c], Int
  5  MUL_I          a b c     R[a] = R[b] * R[c], Int
  6  DIV_I          a b c     Int quotient, truncated toward zero
  7  MOD_I          a b c     Int remainder, sign of the dividend; a divisor of
                              -1 gives 0
  8  NEG_I          a b       R[a] = -R[b], Int
  9  NOT            a b       Bool not
 10  LT_I           a b c     R[a] = R[b] < R[c], Int, gives Bool
 11  LE_I           a b c     <=, Int
 12  EQ             a b c     equality (18.4.3)
 13  NE             a b c     not EQ
 14  JUMP           bx        go to instruction bx
 15  JUMP_IF_FALSE  a bx      go to bx when Bool R[a] is false
 16  JUMP_IF_TRUE   a bx      go to bx when Bool R[a] is true
 17  CALL           a bx      call function bx with window R[a..] (18.4.5)
 18  CALL_BUILTIN   a bx      call builtin bx with window R[a..] (18.5)
 19  RETURN         a         return R[a]
 20  ADD_F          a b c     Float add; also two Float32s
 21  SUB_F          a b c     Float subtract
 22  MUL_F          a b c     Float multiply
 23  DIV_F          a b c     Float divide; a zero divisor (either sign) fails
 24  NEG_F          a b       Float negate; also one Float32
 25  LT_F           a b c     Float < to Bool; NaN gives false
 26  LE_F           a b c     Float <= to Bool
 27  CONCAT         a b c     String R[b] + R[c]
 28  TO_TEXT        a b       the text form of R[b] (2.4 of 02)
 29  INSPECT        a b       the debug form of R[b]
 30  LIST           a b c     R[a] = the List of window R[b..b+c-1]
 31  LIST_LEN       a b       R[a] = the size of List R[b]
 32  LIST_GET       a b c     R[a] = R[b][R[c]]
 33  STRUCT         a b c     R[a] = a struct of type c, fields from R[b..]
 34  FIELD          a b c     R[a] = field c of struct R[b]
 35  ENUM           a b c     R[a] = variant c with payload R[b..]
 36  IS_VARIANT     a b c     R[a] = whether enum R[b] has variant c
 37  PAYLOAD        a b c     R[a] = payload item c of enum R[b]
 38  SAME           a b c     the case literal test (18.4.3)
 39  TAIL_CALL      a bx      as CALL, replacing the frame (18.4.5)
 40  TRY            a b       if Result R[b] is ok, R[a] = its value; else
                              return it
 41  IS_OK          a b       R[a] = whether Result R[b] is ok
 42  RESULT_VALUE   a b       R[a] = the value of Result R[b] (the error's value
                              for an error)
 43  MAP            a b c     R[a] = the Map of c pairs, key R[b+2i] value
                              R[b+2i+1]
 44  MAP_GET        a b c     R[a] = R[b][R[c]]
 45  CALL_VALUE     a b       call the function value R[a] with b arguments
                              R[a+1 ..] (18.4.5)
 46  CLOSURE        a bx      R[a] = function value of bx with captures R[a..]
 47  RANGE          a b c     R[a] = the Range from Int R[b] to Int R[b+1]; c 0
                              inclusive, 1 exclusive
 48  RANGE_BOUNDS   a b       R[a] first, R[a+1] last included, R[a+2] non-empty
                              flag, of Range R[b]
 49  STRUCT_WITH    a b c     R[a] = a copy of struct R[b] with the fields of
                              update c set from R[b+1..]
 50  GLOBAL         a bx      R[a] = G[bx]
 51  GLOBAL_SET     a bx      G[bx] = R[a]
 52  TRY_STEP       a b       TRY in the block of a Lazy method
 53  JUMP_VARIANT   a b c     jump table on the variant of enum R[a] (18.4.3)
 54  NO_MATCH       a         fail with RUNTIME-CASE-NO-MATCH, showing R[a]
 55  ADD_U          a b c     UInt64 add
 56  SUB_U          a b c     UInt64 subtract
 57  MUL_U          a b c     UInt64 multiply
 58  DIV_U          a b c     UInt64 divide
 59  MOD_U          a b c     UInt64 remainder
 60  LT_U           a b c     UInt64 < to Bool
 61  LE_U           a b c     UInt64 <= to Bool
```

The loader checks, besides register operands and windows:

- CONST: bx in constants.
- STEP: a >= 1; spans s..s+a-1 in range.
- JUMP: bx in the function; a backward target is a STEP.
- JUMP_IF_FALSE: as JUMP.
- JUMP_IF_TRUE: as JUMP.
- CALL: bx in functions; the function has no captures; window of its params;
  not the entry of a file with globals.
- CALL_BUILTIN: bx in builtins; window of its arity; spans s..s+arity.
- LIST: window of c.
- STRUCT: c in structs; window of its field count.
- FIELD: c below the largest field count of any struct.
- ENUM: c in variants; window of its arity.
- IS_VARIANT: c in variants.
- PAYLOAD: c below the largest arity of any variant.
- TAIL_CALL: as CALL, but no argument-span check for a prelude function.
- MAP: c <= 255; window of 2c.
- CALL_VALUE: window R[a .. a+b].
- CLOSURE: bx in functions; window of its captures; not an entry with globals.
- RANGE: window of 2; c <= 1.
- RANGE_BOUNDS: window of 3 at a.
- STRUCT_WITH: c in updates; window of 1 + its field count.
- GLOBAL: bx in globals.
- GLOBAL_SET: only in the entry function of a file with globals, which has no
  backward jump.
- JUMP_VARIANT: c >= 1; b + c <= variants; c JUMPs follow, then one more
  instruction.

There are 62 opcodes. An opcode of 62 or more is `unknown opcode`. The VM's
own fused opcodes (numbered from 62 in the C VM) never appear in a file; the
loader makes them after the checks, and a second VM may ignore the idea
(03, "Fused opcodes").

The checks of the whole function, besides the per instruction ones:

- The last instruction is `RETURN` or `JUMP`.
- The first instruction is `STEP`, unless the function has at most 2
  instructions and none of them is `CALL`, `TAIL_CALL`, `CALL_BUILTIN` or
  `CALL_VALUE`.
- Every backward jump (a target at or before the jump) lands on a `STEP`.
  With the rule above, every loop and every recursion charges a step.
- A function with a `GLOBAL_SET` has no backward jump.
- `CALL_BUILTIN` of a builtin whose key starts with `__` is allowed only in a
  function with the prelude flag.
- The jump-table `JUMP`s of a `JUMP_VARIANT` are checked as jumps.

Run-time tag checks are not done by the loader. An operand of the wrong tag
(a file that no checker made) ends the run with `RUNTIME-INTERNAL`; a second VM
must do the same and must not read memory past what a tag allows.

#### 18.4.3 Semantics that need a rule

- **Int** (`_I`): int64 with overflow checks. An overflow, `INT64_MIN / -1` and
  `-INT64_MIN` fail with `RUNTIME-INTEGER-OVERFLOW`; a zero divisor fails with
  `RUNTIME-DIVISION-BY-ZERO`.
- **UInt64** (`_U`): operands are two UInt64 values; a result outside 0 to
  2^64-1 is `RUNTIME-INTEGER-OVERFLOW`; a zero divisor is
  `RUNTIME-DIVISION-BY-ZERO`. An Int operand is `RUNTIME-INTERNAL`.
- **Float** (`_F`): binary64 IEEE operations. `DIV_F` checks the divisor first:
  zero (+0.0 or -0.0) fails with `RUNTIME-DIVISION-BY-ZERO` whatever the left
  operand. Two Float32 operands take the same opcodes: the operation runs in
  binary64 and is rounded once to binary32. A Float with a Float32 is a wrong
  tag.
- **`EQ`, `NE`:** both operands must have the same tag, one of Int, Float
  (`==` of the doubles: NaN is not equal to itself and `-0.0 = 0.0`), UInt64,
  Float32, Bool, Nil (always equal), String (same bytes) or Range (same start,
  end and kind). Any other pair is `RUNTIME-INTERNAL`.
- **`SAME`:** false when the tags differ; Float and Float32 compare by `eqv?`
  (NaN is the same as NaN, `0.0` is not the same as `-0.0`); other pairs as
  `EQ`.
- **`LIST_GET`:** `0 <= index < size` on the int64, else
  `RUNTIME-INDEX-OUT-OF-RANGE`. **`MAP_GET`:** a missing key is
  `RUNTIME-KEY-NOT-FOUND`. `MAP` puts its pairs in order with `Map.put`: a
  repeated key keeps its first position and takes the last value. A Map key is
  an Int, UInt64, Ref, String or Bytes (`agc_key_hash` in `vm/map.c`); another
  tag is `RUNTIME-INTERNAL`.
- **`FIELD`, `PAYLOAD`:** read item `c` of the value's own items; past them is
  `RUNTIME-INTERNAL` at span 0. The loader checks `c` only against the largest
  count of the file.
- **`STRUCT_WITH`:** the receiver must be a struct of the update's type with
  that type's field count, else `RUNTIME-INTERNAL` at span 0.
- **`ENUM`** of a variant with arity 0 gives the one shared value of that
  variant. **`IS_VARIANT`** compares the global variant number.
- **`JUMP_VARIANT a b c`** is followed by `c` `JUMP` instructions, the table.
  With `v` the global variant number of `R[a]`: if `b <= v < b + c`, continue
  at the target of table entry `v - b`; otherwise continue at the instruction
  after the table.
- **`RANGE`:** both ends are Ints. `RANGE_BOUNDS` gives the first value, the
  last included value and whether the range is non-empty.
- **`TO_TEXT` and `INSPECT`** charge their work as turn cost (18.4.6). Their
  text is defined in [§2.4](02-reference-behavior.md).
- **`GLOBAL`** of a slot that holds Void (never set) is `RUNTIME-INTERNAL`.
  `GLOBAL_SET` runs only in the entry function, once, before `main`, so the
  table is read-only afterwards.
- **`NO_MATCH`:** `RUNTIME-CASE-NO-MATCH` at its span.

#### 18.4.4 Steps and the step limit

`STEP a` charges `a` steps against the `--max-steps` budget and against the turn
quantum (18.4.6). With a limit, if fewer than `a` steps remain, say `k < a`, the
run fails with `RUNTIME-STEP-LIMIT` at span `s + k`; the `k` steps before it
count as run. Without a limit the budget is unbounded, and the turn quantum
still counts. All tasks share the one counter. `CALL`, `TAIL_CALL` and `RETURN`
charge nothing. The rules of which source construct charges a step are in
[§2.1](02-reference-behavior.md); the compiler writes the `STEP`s, so a VM only
counts them. The step count of a run is part of each golden (18.7).

#### 18.4.5 Calls, frames, tail calls and closures

A **frame** has a function, a program counter, a base into the task's register
file, and the register that gets its result.

- **`CALL a bx`:** push a frame for function `bx` whose base is the caller's
  base plus `a`. The caller's `R[a ..]` window is the callee's parameters
  `R[0 ..]`. The result of `RETURN` is written to the caller's `R[a]`. The
  callee's other registers keep whatever the register file held.
- **`CALL_VALUE a b`:** `R[a]` is a function value. Its function must take
  exactly `b` parameters and the value must hold as many captured values as the
  function has captures, else `RUNTIME-INTERNAL`. The callee's base is the
  caller's base plus `a + 1`; its parameters are `R[a+1 .. a+b]` and its
  captures are copied into the registers after the parameters; the result goes
  to the caller's `R[a]`.
- **`CLOSURE a bx`:** `R[a]` becomes a function value of function `bx` holding
  a copy of `R[a .. a+n-1]`, `n` being the function's captures. It is a
  snapshot.
- **`TAIL_CALL a bx`:** the current frame is replaced: the `params` registers
  `R[a ..]` move down to `R[0 ..]`, the function and the pc change to the
  callee's, and the frame keeps its caller and result register. Call depth does
  not grow. The loader forbids a function with captures as the target of `CALL`
  and `TAIL_CALL`, since only `CALL_VALUE` fills captures.
- **`RETURN a`:** pop the frame and write `R[a]` to its result register. When
  the last frame of a task is popped, the value is the task's result.
- **`TRY a b`:** if `R[b]` is an error Result, it is returned like `RETURN`
  from the current frame. In the only frame of the main task it is
  `RUNTIME-INTERNAL`.
- **`TRY_STEP`** is `TRY` for the block that a `Lazy` terminal calls: on an
  error it also marks the frame below, which must be that terminal's native
  frame, so the terminal ends with that error; else `RUNTIME-INTERNAL`. A VM
  with no `Lazy` never sees it.
- **Limits.** A task has at most 10,000 frames (`AGC_DEFAULT_DEPTH`), or as many
  as `--max-depth` says, up to 1,000,000 (`AGC_DEPTH_LIMIT`); one more is
  `RUNTIME-STACK-OVERFLOW` (`call depth limit exceeded`). The register file
  of a task is at most 2^24 values; past it is the same error. Native frames
  (below) do not count toward the depth.
- **Native frames.** The builtins `List.map`, `filter`, `reduce`, `each`,
  `any?`, `all?`, `sort_by`, `Range.each`, `Int.times`, `Int.upto`,
  `Int.downto`, `File.each_line` and the `Lazy` terminals call a function value
  once per item. `CALL_BUILTIN` does not call the interpreter from C: it pushes
  a native frame that holds the state, and the interpreter pushes each callback
  as an ordinary frame and resumes the native frame when it returns. So a task
  may block (a channel, a sleep) inside a callback and the VM needs no C
  recursion. A VM that runs callbacks by recursion would work for programs that
  never block in a callback; it must then say so as a limit of its profile.

#### 18.4.6 Tasks, yield points and the minimal VM

The scheduler, the run queue, parking and timers are in
[§10.2](10-io-scheduler.md); here is what the bytecode gives it:

- A task starts with one frame: the entry function for the main task, and for
  a spawned task the function value of `Task.spawn`, with its argument when
  there is one, called as by `CALL_VALUE`.
- A turn ends at a `STEP` when the turn quantum of 2,000 steps
  (`AGC_TURN_STEPS`) is spent, at an instruction that charged turn cost
  (`CONCAT`, `TO_TEXT`, `INSPECT`, `EQ`, `NE` and `SAME` on Strings, `MAP`,
  `MAP_GET`, `STRUCT_WITH`, and the builtins that charge by size), and when a
  builtin parks the task (a channel, a task, a timer, a read). The order in
  which tasks print can depend on where turns end, so a VM that runs the goldens
  with several tasks has to follow §10.2 for the quantum and the costs.
- `STEP` is the only instruction that a loop must pass, so it is the only place
  where a pure loop can yield or be stopped.
- A parked builtin is called again when its task is woken (a retry) or has its
  result written to the register it names, by the scheduler.
- At the end of the run, when the main task returns, tasks that are ready or
  parked never run again ([§10.2](10-io-scheduler.md)).

What a minimal single-scheduler VM may leave out (it must still parse and check
the file, then refuse with a clear message when it meets the feature):

- **UInt64** (opcodes 55 to 61, constant kind 8, type kind 17): refuse the
  file at load.
- **Float32** (constant kind 9, type kind 18, Float32 operands of the `_F`
  opcodes): refuse at load or at the operation.
- **`Lazy`** (`TRY_STEP`, builtins `__lazy_*`): refuse at load.
- **Typed JSON** (types, decodable records, the last three sections): parse
  them and keep nothing; refuse `JSON.decode` and `JSON.schema` at the call.
- **Turn cost:** skip it; only the order of task output can differ.
- **Fused opcodes, JIT, profile, coverage:** not in the file; nothing to do.
- **Several schedulers:** one scheduler is the model of the goldens.

Every other opcode is needed: the compiler writes `JUMP_VARIANT`, `NO_MATCH`,
`STRUCT_WITH`, `TRY`, `CLOSURE` and `CALL_VALUE` for ordinary programs.

### 18.5 Builtin calls

A builtin is named in the file by the pair `(key, arity)` of the Builtins
section, and a call is `CALL_BUILTIN a bx` where `bx` is the position of the
pair in that section. There is no builtin number that is stable between files:
each file has its own table, and the writer adds a pair when the program first
calls it.

- The **key** is the implementation key of the compiler catalog
  (`compiler/catalog/builtins_<module>.agc`), such as `puts` (for both `puts`
  and `IO.puts`), `Map.get.optional`, `String.index_of.optional`,
  `Bytes.Builder.write`. Overloads are separate pairs by arity
  (`Map.get.optional` 2 and `Map.get` 3, `ok` 0 and 1). The VM finds the pair in
  its own table (the first match wins); there is no other way to find a builtin.
- The **call** reads its arguments from the window `R[a .. a+arity-1]`, in
  order, and writes the result to `R[a]`. The loader checks the window against
  the arity. An argument that is a block or `&name` is a function value.
- The **spans** `s .. s+arity` are the call and each argument; a builtin that
  fails at an argument reports that argument's span.
- A key that starts with `__` is **prelude-only** (`__fail_arg(code, index,
  message)` and the `__lazy_*` builtins): the loader allows its call only in a
  function with the prelude flag.
- A builtin may **park** the task (return to the scheduler and be resumed with
  its result), start a **native frame** (18.4.5) or just return. It may charge
  turn cost by the size of its arguments and result. It fails with a `RUNTIME-`
  diagnostic at the call span, or returns an `Error` Result for an expected
  failure; which one each builtin does is in
  [`site/content/library/`](../../site/content/library/) and
  [`docs/grammar/06b-builtins.md`](../grammar/06b-builtins.md).
- A builtin that the run denies (`--deny-fs`, `--deny-net`, `--deny-run`,
  `--deny-env`) returns an error Result of kind `denied.*`; this is not an
  unknown builtin.

#### 18.5.1 The `core` profile

A VM that does not implement all the builtins of the C VM declares a profile:
the set of `(key, arity)` pairs it implements. This is the proposed `core`
profile for a small VM: Int, Float, String, List, Map, Set, Range, Result and
Optional, untyped JSON, cooperative tasks and channels, timers and clocks, and
standard input and output. Every pair below exists in the C VM (a test,
`tests/test_bytecode_format_doc.py`, checks the names against the tables of
`vm/`).

```text
stdio   puts/1 IO.print/1 IO.warn/1 IO.inspect/1 IO.gets/0 IO.gets!/0
        IO.read/0 IO.flush/0 IO.eof?/0 System.args/0 System.program_name/0
        System.exit/1
result  ok/0 ok/1 error/1 Result.ok?/1 Result.unwrap!/1 Result.unwrap_or/2
        Result.message/1 Error.is_a?/2 Optional.equal/2 Value.equal/2
        Enum.name/1 Enum.parse/3 __fail_arg/3
int     Int.abs/1 Int.pow/2 Int.gcd/2 Int.clamp/3 Int.bit_and/2 Int.bit_or/2
        Int.bit_xor/2 Int.bit_not/1 Int.shift_left/2 Int.shift_right/2
        Int.shift_right_unsigned/2 Int.times/2 Int.upto/3 Int.downto/3
float   Float.from_int/1 Float.to_int/1 Float.to_int!/1 Float.abs/1
        Float.floor/1 Float.ceil/1 Float.round/1 Float.clamp/3 Math.sqrt/1
        Math.exp/1 Math.log/1 Math.log10/1 Math.sin/1 Math.cos/1
        String.from_int/1 String.from_float/1
string  String.length/1 String.bytesize/1 String.upcase/1 String.downcase/1
        String.trim/1 String.split/2 String.join/2 String.contains?/2
        String.starts_with?/2 String.ends_with?/2 String.replace/3
        String.slice/3 String.index_of.optional/2 String.compare/2
        String.at/2 String.reverse/1 String.code/1 String.from_code/1
        String.to_int/1 String.to_int!/1 String.to_float/1 String.to_float!/1
        String.multiply/2 Format.int/3 Format.float/4 Format.text/3
list    List.concat/2 List.size/1 List.append/2 List.at/2 List.set/3
        List.repeat/2 List.take/2 List.drop/2 List.reverse/1 List.sort/1
        List.map/2 List.filter/2 List.reduce/3 List.each/2 List.any?/2
        List.all?/2 List.sort_by/2 Range.size/1 Range.to_a/1
        Range.include?/2 Range.first/1 Range.last/1 Range.each/2
map     Map.put/3 Map.has_key?/2 Map.size/1 Map.keys/1 Map.values/1
        Map.get.optional/2 Map.get/3 Map.delete/2 Set.new/1 Set.add/2
        Set.delete/2 Set.include?/2 Set.size/1 Set.empty?/1 Set.to_a/1
        Set.union/2 Set.intersection/2 Set.difference/2 Set.subset?/2
json    JSON.parse/1 JSON.encode/1 JSON.from/1 JSON.object/1 JSON.array/1
        JSON.null/0 JSON.null?/1 JSON.get/2 JSON.at/2 JSON.string/1
        JSON.int/1 JSON.float/1 JSON.bool/1 JSON.list/1 JSON.kind/1
        JSON.node/1
tasks   Task.spawn/1 Task.spawn/2 Task.await/1 Task.await/2
        Task.await_result/1 Task.await_result/2 Task.cancel/1 Task.current/0
        Task.id/1 Task.alive?/1 Task.pending_count/0 Task.sleep/1
        Channel.new/0 Channel.new/1 Channel.send/3 Channel.recv/2
        Channel.close/1 Channel.close/2 Channel.closed?/1 Channel.empty?/1
time    Time.now_ms/0 Time.monotonic_ms/0 Time.monotonic_ns/0
```

`__fail_arg/3` is in the profile because the prelude functions of ordinary
programs call it; it is the only `__` builtin of the profile. The profile has
no typed JSON (`JSON.decode`, `JSON.schema`), no Bytes, UInt64, Float32 or
narrow integers, no files, paths, processes,
sockets, TLS, HTTP, regular expressions, crypto, logging, random numbers,
`Task.map`, task links and monitors, actors, `Native.*` calls or `Lazy`.
`Time` is the clock; `Task.sleep` and the timeout of `Task.await` are the
timers.

A VM of this profile **refuses** every other pair, which it must still accept
at load so that a program that never reaches the call runs. The call fails with
a `RUNTIME-` diagnostic at the call span. The proposed code is
`RUNTIME-UNSUPPORTED-BUILTIN`, with the message `<key>/<arity> is not in this
VM's profile`. The C VM never raises it, so no golden has it. A VM that
refuses at load instead (exit 2, `invalid bytecode: unknown builtin`) is
conformant with the C VM's loader but cannot run programs that have the call on
a path that does not run.

### 18.6 Safety of the reader

A `.agcb` file is untrusted ([§1](README.md#1-overview), trust model). A VM
that loads files from outside must keep the checks above and the rules of
[§8](08-loader-and-cli.md#8-loader-safety): bounds on every read and count,
memory charged before it is taken, every index checked, backward jumps only to
`STEP`, `GLOBAL_SET` only in the entry. A VM that loads only files it compiled
itself may skip them, and must say so.

### 18.7 Conformance

The goldens of `tests/fixtures/vm/` are the executable specification of the
language and of the format together. Each `NAME.agc` has `NAME.expected`, a
JSON object with `exit` (exit code), `code` (the diagnostic code or null),
`steps`, `stdout` (lines) and `stderr` (lines of the program's own stderr).

To run one fixture on a second VM:

```text
dist/agentica compile tests/fixtures/vm/NAME.agc -o NAME.agcb
SECOND_VM [options] -- NAME.agcb ARGS...
```

with the sidecars of the fixture, when they exist: `NAME.stdin` is the standard
input, `NAME.args` the program arguments (double-quoted strings; `@fixtures/x`
is the absolute path of `tests/fixtures/x`, `@tmp` a fresh scratch folder),
`NAME.env` the environment (`("NAME" . "value")` pairs), `NAME.channel` a
program for the channel peer, and a name that starts with `spawn-denied` runs
with process spawning denied. The goldens are taken at one scheduler
(`AGENTICA_SCHEDULERS=1`) with `LC_ALL=C.UTF-8` and `LANG=C.UTF-8`, and the VM
runs with `--json`, `--source-root` set to the folder `tests/fixtures/vm` (so
stored names print under it), `--deny-run` for the `spawn-denied*` fixtures, and
`--max-steps N` in the sweeps. `tests/vm_diff_support.py` is the reference
runner (the `Fixture` class reads the sidecars) and
[§12.1](12-testing.md) describes the checks:

- The exit code, stdout and the program's stderr are equal to the golden.
- The diagnostic code is the `code` of the last stderr line, a JSON
  diagnostic, when the exit code is 1 (and that line is not a task crash
  record); that line is cut from the stderr before it is compared. It equals
  `code`. Message text and spans are not compared.
- The steps: the VM may charge fewer than `steps`, and at most
  `max(10, steps / 10)` more. Runs with `--max-steps N` must give the golden
  outcome, or exit 1 with `RUNTIME-STEP-LIMIT` and a prefix of the stdout and
  stderr of the golden.
- The `NAME.stack.*` sidecars pin the `--ai`, `--json` and plain stack formats;
  a VM that does not print them skips them.

The bytecode is made by the product front end, so the format is tested in both
directions: the same `.agcb` must run on the C VM and the second VM.

**Fixtures outside the profile.** No marker is stored. A runner computes it from
the compiled file, with the tables of this file: a fixture is in the `core`
profile when every `(key, arity)` of its Builtins section is in 18.5.1 and the
file has no constant of kind 8 or 9, no opcode from 55 to 61 or `TRY_STEP`, and
no type of kind 11 to 18. A fixture that fails the test is reported as
`outside core` and not as a failure. A fixture that passes the test but cannot
run for another reason (for example it reads a terminal) goes on a skip list
that the second VM's runner keeps, with the reason, so the list of what is
skipped is in the repository of the VM that skips it. A fixture that is in the
profile must pass.
