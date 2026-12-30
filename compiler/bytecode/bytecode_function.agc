## Encodes one function of the program: the instructions as four u16 words, a
## label as the number of the instruction after it, and runs of `step` gathered and merged. What the instructions name
## (constants, struct updates, builtins, functions) is a hole (Value), and their spans are runs of the unit: the join
## (bytecode_join.agc) gives both their numbers in the program.
##
## A function body is flat, so this is a loop over the instructions and uses no recursion.

import Ir from "../lower/ir"
import Ref from "../lower/lower_ref"
import Types from "../syntax/types"
import Wire from "bytecode_bytes"
import Failure from "bytecode_failure"
import Pool from "bytecode_pool"
import Spans from "bytecode_spans"
import {MAX_U16, NEEDS, OPCODES, PAIR_OPS, SINGLE_OPS, STEP_PASSES, WIDE_OPS} from "bytecode_tables"

## What the writer has interned so far: the entries of the constant, struct update, builtin, span and type sections,
## and the records of the functions, structs, enums, decodable structs and enums, struct instances and field defaults.
## A program that starts with those entries is written over them (Writer.write_over).
struct Tables
  constants: Pool.Pool
  updates: Pool.Pool
  builtins: Pool.Pool
  spans: Spans.Table
  types: Pool.Pool
  written: Written
end

## The records the writer wrote for the entries of each table (Wire.Prefix), the place of each struct and enum of
## those tables by its name and by `#N`, and the text of each source as written.
struct Written
  functions: Wire.Prefix
  structs: Wire.Prefix
  enums: Wire.Prefix
  decodable: Wire.Prefix
  decodable_enums: Wire.Prefix
  instances: Wire.Prefix
  defaults: Wire.Prefix
  struct_index: Map[String, Int]
  enum_index: Map[String, Int]
  texts: List[String]
end

## What a hole in the code stands for, by its number in the unit: an entry of the constant, builtin or update table
## (the struct by its name, or by its number when that is ""), or a number of the program and what to add to it.
enum Value
  Constant(Ir.Imm)
  Builtin(String, Int)
  Update(String, Int, List[Int])
  Number(Ref.Ref, Int)
end

## The values and the span runs that the functions of one unit share.
struct Shared
  values: List[Value]
  index: Map[String, Int]
  runs: Spans.Runs
end

## A function as it is in the file but for the numbers of the program: its header is that of `function`, which has no
## body here and whose file is that of the program. holes is a place in `code` and a number of a value, one after the
## other; refs the run of each instruction, and own that of the function.
struct Encoded
  function: Ir.Function
  code: Bytes
  holes: List[Int]
  refs: List[Int]
  own: Int
  prelude: Bool
end

struct Coded
  shared: Shared
  encoded: Encoded
end

## Encodes a function that holds names, or numbers in place of them. files has the number of each of its files, and
## blocks what the number of a block of its Ir.Unit adds to that of the first block of the code. A function with more
## than 65,535 registers is left with no code: the join refuses it in its turn (`check_registers`), so that the problem
## reported is that of the first function that has one.
def encode(program: Ir.Program, shared: Shared, function: Ir.Function, files: List[Int], blocks: Int) -> Result[Coded]
  body: List[Ir.Instr] = []
  if function.slots <= MAX_U16
    body = gather_steps(function.body)
  end

  labels = label_pcs(body)
  values = shared.values
  index = shared.index
  runs = shared.runs
  code: List[Int] = []
  holes: List[Int] = []
  refs: List[Int] = []
  at = 0
  while at < body.size
    instr = body[at]
    op = instr.op
    if op == "label"
      at += 1
      next
    end

    run = 1
    if op == "step"
      run = step_run_end(body, at) - at
      code = code.concat([OPCODES[op], 0, run % 256, run / 256, 0, 0, 0, 0])
    else
      found = try operands(program, function, files, labels, instr, blocks)
      words = try instr_words(program, instr, found)
      if found.value.some?
        value = found.value.unwrap!
        key = value_key(value)
        number = index.get(key, -1)
        if number < 0
          number = values.size
          index = index.put(key, number)
          values = values.push(value)
        end

        holes = holes.push(code.size + 2 + 2 * found.hole).push(number)
      end

      code = code.concat(words)
    end

    interned = Spans.intern_run(runs, body, at, run, files)
    runs = interned.runs
    refs = refs.push(interned.id)
    at += run
  end

  # The span of the function comes after those of its instructions.
  own = Spans.intern_one(runs, function.file, function.span, files)
  encoded = Encoded(
    function: function.with(body: [], file: files[function.file]),
    code: Bytes.from_list(code).unwrap!,
    holes: holes,
    refs: refs,
    own: own.id,
    prelude: Ir.prelude_file?(program, files[function.file]),
  )

  ok(Coded(shared: Shared(values: values, index: index, runs: own.runs), encoded: encoded))
end

## BYTECODE-LIMIT when the function has more than 65,535 registers.
def check_registers(program: Ir.Program, encoded: Encoded) -> Result[Void]
  function = encoded.function
  return ok() if function.slots <= MAX_U16

  error(Failure.limit(program, function.file, "registers in one function", function.span))
end

## The constant of the table for the value, added when it is new.
def intern_constant(constants: Pool.Pool, imm: Ir.Imm) -> Pool.Interned
  Pool.intern(constants, constant_key(imm), constant_bytes(imm))
end

## The text that stands for a constant in the table: two constants are one entry when this is the same. The tag keeps
## an Int, a Float (by its bits, so 0.0 and -0.0 differ), a Bool, a String and a Bytes apart.
def constant_key(imm: Ir.Imm) -> String
  case imm
    Ir.Imm.Void -> "v"
    Ir.Imm.Nil -> "n"
    Ir.Imm.Bool(flag) -> "b#{flag}"
    Ir.Imm.Int(number) -> "i#{number}"
    Ir.Imm.UInt64(number) -> "u#{number}"
    Ir.Imm.Float(number) -> "f#{Float.to_bits(number)}"
    Ir.Imm.Float32(text) -> "g#{text}"
    Ir.Imm.Text(text) -> "s#{text}"
    Ir.Imm.Bytes(text) -> "y#{text}"
    Ir.Imm.Type(type) -> "t#{Types.tag(type)}:#{Types.json_name(type)}"
  end
end

## The body with each `step` of a straight-line run moved up to the step before it, past the instructions of
## STEP_PASSES, so the run is written as one `STEP n`.
def gather_steps(body: List[Ir.Instr]) -> List[Ir.Instr]
  out: List[Ir.Instr] = []
  held: List[Ir.Instr] = []
  gathering = false
  for instr in body
    if instr.op == "step"
      out = out.push(instr)
      gathering = true
    elsif gathering and STEP_PASSES.include?(instr.op)
      held = held.push(instr)
    else
      out = out.concat(held).push(instr)
      held = []
      gathering = false
    end
  end

  out.concat(held)
end

## The place after the run of `step` instructions that starts at `at`. A run is cut at 65,535, the most one instruction
## counts.
def step_run_end(body: List[Ir.Instr], at: Int) -> Int
  stop = at
  while stop < body.size and stop - at < MAX_U16 and body[stop].op == "step"
    stop += 1
  end

  stop
end

## The number of the instruction each label stands before, counting a run of steps as one instruction.
def label_pcs(body: List[Ir.Instr]) -> Map[Int, Int]
  labels: Map[Int, Int] = {}
  pc = 0
  at = 0
  while at < body.size
    op = body[at].op
    if op == "label"
      labels = labels.put(body[at].args[0], pc)
      at += 1
    else
      pc += 1
      if op == "step"
        at = step_run_end(body, at)
      else
        at += 1
      end
    end
  end

  labels
end

private

# The operands an instruction is written with: the opcode and three u16 operands, or, when generic, the operands it
# has. value is what the hole in it stands for, and hole the place of its operand, which is 0 here.
struct Operands
  a: Int
  b: Int
  c: Int
  generic: Bool
  value: Optional[Value]
  hole: Int
end

# The text that stands for a value in the unit.
def value_key(value: Value) -> String
  case value
    Value.Constant(imm) -> constant_key(imm)
    Value.Builtin(name, arity) -> "B#{arity}:#{name}"
    Value.Update(name, number, positions) -> "U#{number}:#{positions}:#{name}"
    Value.Number(ref, added) ->
      case ref
        Ref.Ref.Function(name) -> "F#{added}:#{name}"
        Ref.Ref.Block -> "K#{added}"
        Ref.Ref.Slot(name) -> "G#{added}:#{name}"
        Ref.Ref.Struct(name) -> "S#{added}:#{name}"
        Ref.Ref.Variant(name) -> "V#{added}:#{name}"
        Ref.Ref.VariantConst(name) -> "C#{name}"
        Ref.Ref.TypeConst(type) -> constant_key(Ir.Imm.Type(type))
      end
  end
end

# The operands of one instruction, which is no `step`. The first case that matches wins, so const and the jumps come
# before WIDE_OPS.
def operands(
  program: Ir.Program,
  function: Ir.Function,
  files: List[Int],
  labels: Map[Int, Int],
  instr: Ir.Instr,
  blocks: Int,
) -> Result[Operands]
  op = instr.op
  args = instr.args
  return error(Failure.internal(program, "unknown opcode #{op}")) if !OPCODES.has_key?(op)

  if NEEDS.has_key?(op) and args.size < NEEDS[op]
    return error(Failure.internal(program, "#{op} needs at least #{NEEDS[op]} operands and has #{args.size}"))
  end

  if op == "call-builtin"
    return ok(with_hole(args, 1, Value.Builtin(instr.name, args[1])))
  elsif instr.name != "" and !joined?(instr)
    return named_operands(program, instr, files, blocks)
  elsif op == "const"
    return ok(with_hole(args, 1, Value.Constant(instr.imm)))
  elsif op == "struct-with"
    return ok(with_hole(args, 2, Value.Update("", args[2], args.drop(3))))
  elsif op == "jump" or op == "jump-if-false" or op == "jump-if-true"
    return jump_operands(program, function, labels, instr)
  elsif WIDE_OPS.include?(op)
    return wide_operands(program, op, args[0], args[1])
  elsif PAIR_OPS.include?(op)
    return ok(plain(args[0], args[1], 0))
  elsif SINGLE_OPS.include?(op)
    return ok(plain(args[0], 0, 0))
  elsif args.size == 3
    return ok(plain(args[0], args[1], args[2]))
  end

  # Any other number of operands is written as given: the loader rejects it.
  ok(Operands(a: 0, b: 0, c: 0, generic: true, value: none, hole: 0))
end

# A `const` of a variant keeps its name (VARIANT_CONST) when it has its number.
def joined?(instr: Ir.Instr) -> Bool
  case instr.imm
    Ir.Imm.Int(_) -> true
    _ -> false
  end
end

def plain(a: Int, b: Int, c: Int) -> Operands = Operands(a: a, b: b, c: c, generic: false, value: none, hole: 0)

# The first operand and, when the hole is the third, the second.
def with_hole(args: List[Int], hole: Int, value: Value) -> Operands
  b = 0
  if hole == 2
    b = args[1]
  end

  Operands(a: args[0], b: b, c: 0, generic: false, value: some(value), hole: hole)
end

# The operands of an instruction that names an entry of the program. The number is where Ref.of says; that of a `const`
# is its second operand.
def named_operands(program: Ir.Program, instr: Ir.Instr, files: List[Int], blocks: Int) -> Result[Operands]
  args = instr.args
  entry = try Ref.of(instr, program.sources[files[instr.file]].file)
  ref = entry.ref
  at = entry.place
  case ref
    Ref.Ref.VariantConst(_) -> ok(with_hole(args, 1, Value.Number(ref, 0)))
    Ref.Ref.TypeConst(_) -> ok(with_hole(args, 1, Value.Number(ref, 0)))
    Ref.Ref.Struct(name) if instr.op == "struct-with" ->
      ok(with_hole(args, at, Value.Update(name, args[at], args.drop(at + 1))))
    Ref.Ref.Variant(_) if instr.op == "jump-variant" ->
      ok(with_hole(args, at, Value.Number(ref, args[at])).with(c: args[2]))
    Ref.Ref.Block -> ok(with_hole(args, at, Value.Number(ref, blocks + args[at])))
    _ -> ok(with_hole(args, at, Value.Number(ref, args[at])))
  end
end

# A wide operand is a 32-bit index that the VM reads from the last two, low half first.
def wide_operands(program: Ir.Program, op: String, a: Int, index: Int) -> Result[Operands]
  return error(Failure.internal(program, "a negative index in #{op}")) if index < 0

  ok(plain(a, index % 65_536, index / 65_536))
end

# jump, jump-if-false and jump-if-true: the register of the test, if there is one, and the number of the instruction
# the label stands before.
def jump_operands(
  program: Ir.Program,
  function: Ir.Function,
  labels: Map[Int, Int],
  instr: Ir.Instr,
) -> Result[Operands]
  args = instr.args
  register = 0
  label = args[0]
  if instr.op != "jump"
    register = args[0]
    label = args[1]
  end

  if !labels.has_key?(label)
    return error(Failure.internal(program, "the function #{function.name} jumps to a missing label"))
  end

  wide_operands(program, instr.op, register, labels[label])
end

# The instruction as bytes: the opcode, a zero, and the operands as u16.
def instr_words(program: Ir.Program, instr: Ir.Instr, found: Operands) -> Result[List[Int]]
  op = instr.op
  if found.generic
    # The operands as given, without padding.
    words = [OPCODES[op], 0]
    for arg in instr.args
      if arg < 0 or arg > MAX_U16
        return error(Failure.internal(program, "an operand of #{op} does not fit in 16 bits"))
      end

      words = words.concat(Wire.u16(arg))
    end

    return ok(words)
  end

  a = found.a
  b = found.b
  c = found.c
  if a < 0 or a > MAX_U16 or b < 0 or b > MAX_U16 or c < 0 or c > MAX_U16
    return error(Failure.internal(program, "an operand of #{op} does not fit in 16 bits"))
  end

  ok([OPCODES[op], 0, a % 256, a / 256, b % 256, b / 256, c % 256, c / 256])
end

# A constant in the file: a tag (0 void, 1 nil, 2 false, 3 true, 4 Int, 5 Float, 6 String, 7 Bytes, 8 UInt64, 9
# Float32) and its value. A Bytes is written as a String is, a length and the bytes; only the tag tells the VM not to
# check them as UTF-8. A Float32 is its decimal text, written the same way.
def constant_bytes(imm: Ir.Imm) -> List[Int]
  case imm
    Ir.Imm.Void -> [0]
    Ir.Imm.Nil -> [1]
    Ir.Imm.Bool(flag) -> flag_bytes(flag)
    Ir.Imm.Int(number) -> [4].concat(Wire.i64(number))
    Ir.Imm.UInt64(number) -> [8].concat(Wire.i64(number))
    Ir.Imm.Float(number) -> [5].concat(Wire.f64(number))
    Ir.Imm.Float32(text) -> [9].concat(Wire.string(text))
    Ir.Imm.Text(text) -> [6].concat(Wire.string(text))
    Ir.Imm.Bytes(text) -> [7].concat(Wire.string(text))
    # The writer has turned it into an Int (bytecode_writer.agc, typed_constants); never written.
    Ir.Imm.Type(_) -> [0]
  end
end

def flag_bytes(flag: Bool) -> List[Int]
  return [3] if flag

  [2]
end
