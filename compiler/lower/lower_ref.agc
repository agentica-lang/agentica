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

## What an instruction names, and the place in Instr.args that its number is added to. A `const` has its value in no
## argument, and place is 0.
struct Entry
  ref: Ref
  place: Int
end

## The entry of an instruction that has a name and is no `call-builtin`. file is the path of its file. LOWER-INTERNAL
## for an instruction that has no such entry.
def of(instr: Ir.Instr, file: String) -> Result[Entry]
  case instr.op
    "enum", "is-variant" -> ok(Entry(ref: Ref.Variant(instr.name), place: 2))
    "jump-variant" -> ok(Entry(ref: Ref.Variant(instr.name), place: 1))
    "call", "tail-call" -> ok(Entry(ref: Ref.Function(instr.name), place: 1))
    "struct", "struct-with" -> ok(Entry(ref: Ref.Struct(instr.name), place: 2))
    "global" -> ok(Entry(ref: Ref.Slot(instr.name), place: 1))
    "closure" ->
      return ok(Entry(ref: Ref.Block, place: 1)) if instr.name == Ir.BLOCK_NAME

      ok(Entry(ref: Ref.Function(instr.name), place: 1))
    "const" ->
      case instr.imm
        Ir.Imm.Text(variant) -> ok(Entry(ref: Ref.VariantConst(variant), place: 0))
        Ir.Imm.Type(type) -> ok(Entry(ref: Ref.TypeConst(type), place: 0))
        _ -> error(failure(instr, file, "the join does not know what #{instr.op} names with #{instr.name}"))
      end

    _ -> error(failure(instr, file, "the join does not know what #{instr.op} names with #{instr.name}"))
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

## The LOWER-INTERNAL of an instruction whose name has no number.
def missing(instr: Ir.Instr, ref: Ref, file: String) -> String
  failure(instr, file, "the program has no #{ref.inspect}, which #{instr.op} names")
end

private

def failure(instr: Ir.Instr, file: String, message: String) -> String
  Failure.pack(Failure.problem(file, "", "LOWER-INTERNAL", message, instr.spans[0], Diag.Help.NoHelp))
end
