## The entries of the program that a lowered instruction takes by name (Ir.Named), and their numbers. The join of the
## IR (lower_join.agc) and that of the bytes (bytecode/bytecode_join.agc) both read them here.

import Diag from "../diagnostics/diagnostic"
import Failure from "../diagnostics/problem"
import Types from "../syntax/types"
import Ir from "ir"

## What an instruction names: a function, a block of the same unit, the slot of a constant, a struct or a variant,
## whose number goes in an operand, or the variant or the JSON type that is the value of a `const`.
enum Ref
  Function(String)
  Block
  Slot(String)
  Struct(String)
  Variant(String)
  VariantConst(String)
  TypeConst(Types.Type)
end

## What the instruction names, which has a name and is no `call-builtin`. file is the path of its file. LOWER-INTERNAL
## for an instruction that has no such entry.
def of(instr: Ir.Instr, file: String) -> Result[Ref]
  case instr.op
    "enum", "is-variant", "jump-variant" -> ok(Ref.Variant(instr.name))
    "call", "tail-call" -> ok(Ref.Function(instr.name))
    "struct", "struct-with" -> ok(Ref.Struct(instr.name))
    "global" -> ok(Ref.Slot(instr.name))
    "closure" ->
      return ok(Ref.Block) if instr.name == Ir.BLOCK_NAME

      ok(Ref.Function(instr.name))
    "const" ->
      case instr.imm
        Ir.Imm.Text(variant) -> ok(Ref.VariantConst(variant))
        Ir.Imm.Type(type) -> ok(Ref.TypeConst(type))
        _ -> unknown(instr, file)
      end

    _ -> unknown(instr, file)
  end
end

## The place in Instr.args of the number of the entry.
def place(op: String) -> Int
  case op
    "enum", "is-variant", "struct", "struct-with" -> 2
    _ -> 1
  end
end

## The number of the entry in the program, or `none` when it has no such entry. blocks is the number of the first block
## of the unit.
def number(ref: Ref, blocks: Int, numbers: Ir.Numbers) -> Optional[Int]
  case ref
    Ref.Function(name) -> numbers.functions.get(numbers.names.get(name, name))
    Ref.Block -> some(blocks)
    Ref.Slot(name) -> numbers.slots.get(name)
    Ref.Struct(name) -> numbers.structs.get(numbers.names.get(name, name))
    Ref.Variant(name) -> numbers.variants.get(numbers.names.get(name, name))
    Ref.VariantConst(name) -> numbers.variants.get(numbers.names.get(name, name))
    Ref.TypeConst(_) -> none
  end
end

private

def unknown(instr: Ir.Instr, file: String) -> Result[Ref]
  message = "the join has no number for the name of #{instr.op}"
  error(Failure.pack(Failure.problem(file, "", "LOWER-INTERNAL", message, instr.spans[0], Diag.Help.NoHelp)))
end
