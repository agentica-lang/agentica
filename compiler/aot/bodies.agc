## The instructions of the marked functions, and of all that they call, read back from the encoded code of a program
## that took modules from entries (app/kept_build.agc): those have no lowered bodies. What Fit and Kernel make of a
## body that was read is what they make of the lowered one.

import Join from "../bytecode/bytecode_join"
import Function from "../bytecode/bytecode_function"
import Spans from "../bytecode/bytecode_spans"
import {OPCODES} from "../bytecode/bytecode_tables"
import Unit from "../bytecode/bytecode_unit"
import Ir from "../lower/ir"
import Ref from "../lower/lower_ref"

## `program`, which has `units` in place of functions, with all its functions. Only those whose linked name is in
## `marked`, and those that they reach by calls, have a body.
def with_bodies(program: Ir.Program, units: List[Unit.Unit], marked: Set[String]) -> Result[Ir.Program]
  numbers = program.linked.unwrap!.numbers
  described = try Join.described(program, units)
  functions = described.program.functions
  # The functions of the units come first in the table, in order.
  places = units.flat_map do |unit: Unit.Unit| unit.functions.map { |encoded| Place(unit: unit, encoded: encoded) } end
  waiting = marked.to_a.flat_map do |name: String| numbers.functions.get(name).to_a end
  seen: Set[Int] = Set.new([])
  at = 0
  while at < waiting.size
    index = waiting[at]
    at += 1
    next if seen.include?(index) or index >= places.size

    seen = seen.add(index)
    body = try body_of(places[index], numbers)
    functions = functions.set(index, functions[index].with(body: body))
    for instr in body
      if CALLS.include?(instr.op)
        waiting = waiting.push(instr.args[1])
      end
    end
  end

  ok(program.with(functions: functions))
end

private

CALLS = Set.new(["call", "tail-call"])

JUMPS = Set.new(["jump", "jump-if-false", "jump-if-true"])

# The bytes of an instruction: the opcode and three operands.
INSTRUCTION = 8

OPS = OPCODES.keys.sort_by do |op: String| OPCODES[op] end

struct Place
  unit: Unit.Unit
  encoded: Function.Encoded
end

# The body, with the number of an instruction as the label before it. A step has one too, since a label that no jump
# goes to is not in the code, and a run of steps ends at it (Function.gather_steps).
def body_of(place: Place, numbers: Ir.Numbers) -> Result[List[Ir.Instr]]
  encoded = place.encoded
  code = encoded.code
  size = code.length / INSTRUCTION
  values: Map[Int, Function.Value] = {}
  for at in 0...(encoded.holes.size / 2)
    values = values.put(encoded.holes[at * 2] / INSTRUCTION, place.unit.values[encoded.holes[at * 2 + 1]])
  end

  targets: Set[Int] = Set.new([])
  for pc in 0...size
    if JUMPS.include?(OPS[code[pc * INSTRUCTION]])
      targets = targets.add(wide(code, pc))
    end
  end

  body: List[Ir.Instr] = []
  for pc in 0...size
    op = OPS[code[pc * INSTRUCTION]]
    if op == "step" or targets.include?(pc)
      body = body.push(Ir.label(pc, encoded.function.file))
    end

    if op == "step"
      step = Ir.instr("step", [], encoded.function.file, [])
      body = body.concat((0...operand(code, pc, 0)).to_a.map do |_at| step end)
    else
      body = body.push(try instr_of(place, pc, op, values.get(pc), numbers))
    end
  end

  ok(body)
end

def instr_of(
  place: Place,
  pc: Int,
  op: String,
  value: Optional[Function.Value],
  numbers: Ir.Numbers,
) -> Result[Ir.Instr]
  code = place.encoded.code
  first = operand(code, pc, 0)
  args = [first, operand(code, pc, 1), operand(code, pc, 2)]
  if op == "jump"
    args = [wide(code, pc)]
  elsif JUMPS.include?(op)
    args = [first, wide(code, pc)]
  end

  run = place.encoded.refs[pc]
  starts = place.unit.starts
  spans = (starts[run]...starts[run + 1]).to_a.map do |at| Spans.at(place.unit.spans, at) end
  file = place.encoded.function.file
  if !spans.empty?
    file = spans[0].file
  end

  instr = Ir.instr(op, args, file, spans.map do |found: Spans.Place| found.span end)
  case value
    none -> ok(instr)
    some(Function.Value.Constant(imm)) -> ok(instr.with(args: [first], imm: imm))
    some(Function.Value.Builtin(name, arity)) -> ok(instr.with(args: [first, arity], name: name))
    some(Function.Value.Update(_, _, _)) -> ok(instr)
    # The type is the text of its name in the program, and no function with one has C.
    some(Function.Value.Number(Ref.Ref.TypeConst(_), _)) -> ok(instr.with(args: [first], imm: Ir.Imm.Text("")))
    some(Function.Value.Number(ref, added)) ->
      number = Ref.number(ref, 0, numbers)
      return error("the program has no #{ref.inspect}") if number.none?

      case ref
        Ref.Ref.VariantConst(_) -> ok(instr.with(args: [first], imm: Ir.Imm.Int(number.unwrap!)))
        Ref.Ref.Function(_) -> ok(instr.with(args: [first, number.unwrap! + added]))
        _ -> ok(instr)
      end
  end
end

def operand(code: Bytes, pc: Int, at: Int) -> Int
  place = pc * INSTRUCTION + 2 + at * 2
  code[place] + code[place + 1] * 256
end

# The index in the last two operands.
def wide(code: Bytes, pc: Int) -> Int = operand(code, pc, 1) + operand(code, pc, 2) * 65_536
