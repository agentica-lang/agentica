## The join: the functions of a program from its lowered units (Ir.Unit), which hold names where the bytecode has
## numbers.

import Types from "../syntax/types"
import Ir from "ir"
import Names from "lower_names"
import Ref from "lower_ref"
import Roots from "lower_roots"

## The function table: the function of each unit in order, `starts` (`<start>`, or nothing), then the blocks of each
## unit in the same order. LOWER-INTERNAL when `Ref.of` does not know what an instruction names, or that has
## no number.
## typed says that a JSON target goes to the writer as its entry in the type table, where a name may stand for several
## types (a session), and not as its name.
def functions(
  units: List[Ir.Unit],
  starts: List[Ir.Function],
  numbers: Ir.Numbers,
  typed: Bool,
) -> Result[List[Ir.Function]]
  table: List[Ir.Function] = []
  first = units.size + starts.size
  for unit in units
    table = table.push(try numbered(unit.function, first, numbers, typed))
    first += unit.blocks.size
  end

  table = table.concat(starts)
  first = table.size
  for unit in units
    count = unit.blocks.size
    for at in 0...count
      table = table.push(try numbered(unit.blocks[at], first, numbers, typed))
    end

    first += count
  end

  ok(table)
end

## What the functions of that table name, by its order: the functions each one calls or takes, and the slots of the
## constants it reads.
def facts(units: List[Ir.Unit], starts: List[Ir.Function], numbers: Ir.Numbers) -> Roots.Facts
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

def callees(named: Ir.Named, blocks: Int, numbers: Ir.Numbers) -> List[Int]
  found = named.callees.map do |callee: Ir.Callee|
    if callee.name == Ir.BLOCK_NAME
      blocks + callee.block
    else
      numbers.functions[numbers.names.get(callee.name, callee.name)]
    end
  end

  found.uniq
end

def slots(named: Ir.Named, numbers: Ir.Numbers) -> List[Int]
  found = named.reads.map do |name: String| numbers.slots[name] end
  found.uniq
end

# The function with numbers. blocks is the number of the first block of its unit.
def numbered(named: Ir.Named, blocks: Int, numbers: Ir.Numbers, typed: Bool) -> Result[Ir.Function]
  files = named.files.map do |file: String| numbers.files[file] end
  body: List[Ir.Instr] = []
  for instr in named.function.body
    if instr.name == "" or instr.op == "call-builtin"
      body = body.push(instr.with(file: files[instr.file]))
    else
      found = try resolved(instr, numbers.names[named.files[instr.file]], blocks, numbers, typed)
      body = body.push(found.with(file: files[instr.file]))
    end
  end

  name = named.function.name
  ok(named.function.with(name: numbers.names.get(name, name), body: body, file: files[0]))
end

# The instruction with the number of the entry that it names added to what its argument holds (Lowering.emit_named), or
# with the id of the variant of a `const` (Lowering.emit_variant_const) or its type (Lowering.emit_type). file is the
# name of its file.
def resolved(instr: Ir.Instr, file: String, blocks: Int, numbers: Ir.Numbers, typed: Bool) -> Result[Ir.Instr]
  entry = try Ref.of(instr, file)
  ref = entry.ref
  case ref
    Ref.Ref.TypeConst(type) -> ok(instr.with(imm: type_imm(Names.renamed(type, numbers.names), typed), name: ""))
    _ ->
      found = Ref.number(ref, blocks, numbers)
      return error(Ref.missing(instr, ref, file)) if found.none?

      ok(numbered_operand(instr, entry, found.unwrap!))
  end
end

def numbered_operand(instr: Ir.Instr, entry: Ref.Entry, number: Int) -> Ir.Instr
  case entry.ref
    Ref.Ref.VariantConst(_) -> instr.with(imm: Ir.Imm.Int(number))
    _ -> instr.with(args: instr.args.set(entry.place, instr.args[entry.place] + number), name: "")
  end
end

# What the VM finds a JSON type by: its name, or its entry in the type table, where a List or a Map is the struct that
# stands for it.
def type_imm(type: Types.Type, typed: Bool) -> Ir.Imm
  return Ir.Imm.Text(Types.json_name(type)) if !typed
  return Ir.Imm.Type(type) if !Types.is?(type, "List") and !Types.is?(type, "Map")

  Ir.Imm.Type(Types.Type.Struct(Types.json_name(type), []))
end
