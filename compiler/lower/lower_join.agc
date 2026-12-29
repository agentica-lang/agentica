## The join: the functions of a program from its lowered units (Lowering.Unit), which hold names where the bytecode has
## numbers. Which other functions, types, constants and files the program has changes the join, not the units.

import Ir from "ir"
import Lowering from "lower_state"
import {VARIANT_CONST} from "lower_tables"

## The number of each entry in the tables of the program: the declared functions, the structs, the variants
## ("Enum.Variant"), the slots of the constants and the source files, by name.
struct Numbers
  functions: Map[String, Int]
  structs: Map[String, Lowering.StructInfo]
  variants: Map[String, Int]
  slots: Map[String, Int]
  files: Map[String, Int]
end

## The function table: the function of each unit in order, `starts` (`<start>`, or nothing), then the blocks of each
## unit in the same order.
def functions(units: List[Lowering.Unit], starts: List[Ir.Function], numbers: Numbers) -> List[Ir.Function]
  table: List[Ir.Function] = []
  first = units.size + starts.size
  for unit in units
    table = table.push(numbered(unit.function, first, numbers))
    first += unit.blocks.size
  end

  table = table.concat(starts)
  first = table.size
  for unit in units
    count = unit.blocks.size
    for at in 0...count
      table = table.push(numbered(unit.blocks[at], first, numbers))
    end

    first += count
  end

  table
end

private

# The function with numbers. blocks is the number of the first block of its unit.
def numbered(named: Lowering.Named, blocks: Int, numbers: Numbers) -> Ir.Function
  own = numbers.files[named.files[0]]
  body = named.function.body.map do |instr: Ir.Instr|
    if instr.name == "" and instr.file == 0
      instr.with(file: own)
    else
      resolved(instr, numbers.files[named.files[instr.file]], blocks, numbers)
    end
  end

  named.function.with(body: body, file: own)
end

# The instruction in its file, with the number of the entry that it names, if it names one, added to what its argument
# holds (Lowering.emit_named).
def resolved(instr: Ir.Instr, file: Int, blocks: Int, numbers: Numbers) -> Ir.Instr
  return instr.with(file: file) if instr.name == "" or instr.op == "call-builtin"

  at = 1
  number = 0
  case instr.op
    "enum", "is-variant" ->
      at = 2
      number = numbers.variants[instr.name]
    "call", "tail-call" -> number = numbers.functions[instr.name]
    "struct", "struct-with" ->
      at = 2
      number = numbers.structs[instr.name].index
    "closure" ->
      number = blocks
      if instr.name != Lowering.BLOCK_NAME
        number = numbers.functions[instr.name]
      end

    "global" -> number = numbers.slots[instr.name]
    "jump-variant" -> number = numbers.variants[instr.name]
    _ -> return variant_const(instr, file, numbers)
  end

  instr.with(args: instr.args.set(at, instr.args[at] + number), name: "", file: file)
end

def variant_const(instr: Ir.Instr, file: Int, numbers: Numbers) -> Ir.Instr
  case instr.imm
    Ir.Imm.Text(variant) -> instr.with(imm: Ir.Imm.Int(numbers.variants[variant]), name: VARIANT_CONST, file: file)
    _ -> instr.with(file: file)
  end
end
