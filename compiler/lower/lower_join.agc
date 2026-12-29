## The join: the functions of a program from its lowered units (Lowering.Unit), which hold names where the bytecode has
## numbers.

import Diag from "../diagnostics/diagnostic"
import Failure from "../diagnostics/problem"
import Types from "../syntax/types"
import Ir from "ir"
import Names from "lower_names"
import Roots from "lower_roots"
import Lowering from "lower_state"

## The number of each entry in the tables of the program: the declared functions, the structs, the variants
## ("Enum.Variant") by linked name, and the source files and the slots of the constants by stable name. names maps a
## stable name to its linked name. typed says that a JSON target goes to the writer as its entry in the type table,
## where a name may stand for several types (a session), and not as its name.
struct Numbers
  functions: Map[String, Int]
  structs: Map[String, Lowering.StructInfo]
  variants: Map[String, Int]
  slots: Map[String, Int]
  files: Map[String, Int]
  names: Map[String, String]
  typed: Bool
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

## What the functions of that table name, by its order: the functions each one calls or takes, and the slots of the
## constants it reads.
def facts(units: List[Lowering.Unit], starts: List[Ir.Function], numbers: Numbers) -> Roots.Facts
  calls: List[List[Int]] = []
  reads: List[List[Int]] = []
  first = units.size + starts.size
  for unit in units
    calls = calls.push(callees(unit.function, first, numbers))
    reads = reads.push(slots(unit.function, numbers))
    first += unit.blocks.size
  end

  # Nothing calls `<start>`: a root has a start of its own.
  calls = calls.concat(List.repeat([], starts.size))
  reads = reads.concat(List.repeat([], starts.size))
  first = calls.size
  for unit in units
    for at in 0...unit.blocks.size
      calls = calls.push(callees(unit.blocks[at], first, numbers))
      reads = reads.push(slots(unit.blocks[at], numbers))
    end

    first += unit.blocks.size
  end

  Roots.Facts(calls: calls, reads: reads)
end

private

def callees(named: Lowering.Named, blocks: Int, numbers: Numbers) -> List[Int]
  found = named.callees.map do |callee: Lowering.Callee|
    if callee.name == Lowering.BLOCK_NAME
      blocks + callee.block
    else
      numbers.functions[numbers.names.get(callee.name, callee.name)]
    end
  end

  found.uniq
end

def slots(named: Lowering.Named, numbers: Numbers) -> List[Int]
  found = named.reads.map do |name: String| numbers.slots[name] end
  found.uniq
end

# The function with numbers. blocks is the number of the first block of its unit.
def numbered(named: Lowering.Named, blocks: Int, numbers: Numbers) -> Result[Ir.Function]
  files = named.files.map do |file: String| numbers.files[file] end
  body: List[Ir.Instr] = []
  for instr in named.function.body
    if instr.name == "" or instr.op == "call-builtin"
      body = body.push(instr.with(file: files[instr.file]))
    else
      found = try resolved(instr, numbers.names[named.files[instr.file]], blocks, numbers)
      body = body.push(found.with(file: files[instr.file]))
    end
  end

  name = named.function.name
  ok(named.function.with(name: numbers.names.get(name, name), body: body, file: files[0]))
end

# The instruction with the number of the entry that it names added to what its argument holds (Lowering.emit_named), or
# with the id of the variant of a `const` (Lowering.emit_variant_const) or its type (Lowering.emit_type). file is the
# name of its file.
def resolved(instr: Ir.Instr, file: String, blocks: Int, numbers: Numbers) -> Result[Ir.Instr]
  name = numbers.names.get(instr.name, instr.name)
  at = 1
  number = 0
  case instr.op
    "enum", "is-variant" ->
      at = 2
      number = numbers.variants[name]
    "call", "tail-call" -> number = numbers.functions[name]
    "struct", "struct-with" ->
      at = 2
      number = numbers.structs[name].index
    "closure" ->
      number = blocks
      if name != Lowering.BLOCK_NAME
        number = numbers.functions[name]
      end

    "global" -> number = numbers.slots[instr.name]
    "jump-variant" -> number = numbers.variants[name]
    "const" ->
      case instr.imm
        Ir.Imm.Text(variant) ->
          return ok(instr.with(imm: Ir.Imm.Int(numbers.variants[numbers.names.get(variant, variant)])))
        Ir.Imm.Type(type) ->
          return ok(instr.with(imm: type_imm(Names.renamed(type, numbers.names), numbers.typed), name: ""))
        _ -> return unknown(instr, file)
      end

    _ -> return unknown(instr, file)
  end

  ok(instr.with(args: instr.args.set(at, instr.args[at] + number), name: ""))
end

# What the VM finds a JSON type by: its name, or its entry in the type table, where a List or a Map is the struct that
# stands for it.
def type_imm(type: Types.Type, typed: Bool) -> Ir.Imm
  return Ir.Imm.Text(Types.json_name(type)) if !typed
  return Ir.Imm.Type(type) if !Types.is?(type, "List") and !Types.is?(type, "Map")

  Ir.Imm.Type(Types.Type.Struct(Types.json_name(type), []))
end

def unknown(instr: Ir.Instr, file: String) -> Result[Ir.Instr]
  message = "the join has no number for the name of #{instr.op}"
  error(Failure.pack(Failure.problem(file, "", "LOWER-INTERNAL", message, instr.spans[0], Diag.Help.NoHelp)))
end
