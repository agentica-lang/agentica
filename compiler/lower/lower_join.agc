## The join: the functions of a program from its lowered units (Lowering.Unit), which hold names where the bytecode has
## numbers.

import Diag from "../diagnostics/diagnostic"
import Failure from "../diagnostics/problem"
import Ir from "ir"
import Lowering from "lower_state"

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
## unit in the same order. LOWER-INTERNAL when an instruction that `resolved` does not know has a name.
def functions(units: List[Lowering.Unit], starts: List[Ir.Function], numbers: Numbers) -> Result[List[Ir.Function]]
  table: List[Ir.Function] = []
  first = units.size + starts.size
  for unit in units
    table = table.push(try numbered(unit.function, first, numbers))
    first += unit.blocks.size
  end

  table = table.concat(starts)
  first = table.size
  for unit in units
    count = unit.blocks.size
    for at in 0...count
      table = table.push(try numbered(unit.blocks[at], first, numbers))
    end

    first += count
  end

  ok(table)
end

private

# The function with numbers. blocks is the number of the first block of its unit.
def numbered(named: Lowering.Named, blocks: Int, numbers: Numbers) -> Result[Ir.Function]
  files = named.files.map do |file: String| numbers.files[file] end
  body: List[Ir.Instr] = []
  for instr in named.function.body
    if instr.name == "" or instr.op == "call-builtin"
      body = body.push(instr.with(file: files[instr.file]))
    else
      found = try resolved(instr, named.files[instr.file], blocks, numbers)
      body = body.push(found.with(file: files[instr.file]))
    end
  end

  ok(named.function.with(body: body, file: files[0]))
end

# The instruction with the number of the entry that it names added to what its argument holds (Lowering.emit_named), or
# with the id of the variant of a `const` (Lowering.emit_variant_const). file is the name of its file.
def resolved(instr: Ir.Instr, file: String, blocks: Int, numbers: Numbers) -> Result[Ir.Instr]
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
    "const" ->
      case instr.imm
        Ir.Imm.Text(variant) -> return ok(instr.with(imm: Ir.Imm.Int(numbers.variants[variant])))
        _ -> return unknown(instr, file)
      end

    _ -> return unknown(instr, file)
  end

  ok(instr.with(args: instr.args.set(at, instr.args[at] + number), name: ""))
end

def unknown(instr: Ir.Instr, file: String) -> Result[Ir.Instr]
  message = "the join has no number for the name of #{instr.op}"
  error(Failure.pack(Failure.problem(file, "", "LOWER-INTERNAL", message, instr.spans[0], Diag.Help.NoHelp)))
end
