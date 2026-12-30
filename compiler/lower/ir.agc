## The VM IR that lowering gives as data. The
## bytecode writer of step 6 reads it.
##
## A function body is a flat list of instructions. A label is an Instr with the op "label" and one argument (the label
## id). The ops are the names of the bytecode instructions (`add-i`, `jump-if-false`, ...). Arguments are registers,
## label ids, function, struct, variant and global indexes, counts and builtin arities, in the order the lowering gives
## them; `const` takes its value in imm and `call-builtin` its name in name. A `const` named `variant` (VARIANT_CONST)
## holds a variant id, which a session's image renumbers. `struct-with` takes dst, window and struct, then the
## positions of the changed fields. Before the join (lower_join.agc), name also holds the linked name of the function,
## struct, variant or constant that an instruction takes by its number, and a variant `const` holds its name as a Text.

import {PRELUDE_PREFIX} from "../syntax/prelude_name"
import Source from "../syntax/source"
import Types from "../syntax/types"

## The name in a `closure` of a block of the same unit; its argument is the number of the block there.
BLOCK_NAME = "#block"

## The value of a `const` instruction. Void and Nil are the values of those types; Bytes is the UTF-8 bytes of its
## text (`"text".bytes` on a literal), a Bytes constant that the VM makes once when it loads the program. Float32 is
## the decimal text of a Float32 literal, which the VM rounds once to binary32 when it loads the program. Type is the
## target of JSON.decode or JSON.schema in a session of `std/code`, which the writer turns into the Int of its
## entry in the type table (a struct, an enum, or an instance of a generic struct), so the call names one entry even
## where a name stands for several.
enum Imm
  Void
  Nil
  Bool(Bool)
  Int(Int)
  UInt64(Int)
  Float(Float)
  Float32(String)
  Text(String)
  Bytes(String)
  Type(Types.Type)
end

## One instruction, or a label. file is the index in Program.sources of the file the spans are in: a Span has no file
## in compiler/, and the spans of one instruction are always in one file.
struct Instr
  op: String
  args: List[Int]
  imm: Imm
  name: String
  file: Int
  spans: List[Source.Span]
end

## One function of the table: a declared function, a kept constant, `<start>` or a block. The span is the one of the
## declaration (the program's for `<start>`), in the file at index file.
struct Function
  name: String
  params: Int
  captures: Int
  slots: Int
  body: List[Instr]
  file: Int
  span: Source.Span
end

## A lowered function before the join, which puts in the numbers of the program: an instruction holds the stable name
## (lower_names.agc) of a function, struct, variant or constant in `name`, not its number (Lowering.emit_named), and
## the number of a file is the place of its key in `files`, the function's own first. callees are the functions and
## blocks that the instructions name, and reads the constants. The numbers of structs and enums in the signature of a
## native function are still those of the program (lower_keep.agc).
struct Named
  function: Function
  files: List[String]
  callees: List[Callee] = []
  reads: List[String] = []
end

## A function by its stable name, or a block of the same unit: BLOCK_NAME and its number there.
struct Callee
  name: String
  block: Int
end

## A declared function or a kept constant, with the block functions made in it, by their number in it.
struct Unit
  function: Named
  blocks: Map[Int, Named]
end

## The number of each entry in the tables of the program: the functions, the structs and the variants ("Enum.Variant")
## by linked name, and the source files and the slots of the constants by stable name. names maps a stable name to its
## linked name, and the constant of a regex literal to the name of its function in the program.
struct Numbers
  functions: Map[String, Int]
  structs: Map[String, Int]
  variants: Map[String, Int]
  slots: Map[String, Int]
  files: Map[String, Int]
  names: Map[String, String]
end

## The code of a module, or of a constant that the program builds, as units that hold names. file is its key.
struct Code
  file: String
  constant: Bool
  units: List[Unit]
end

## The functions of a program before the join, which are those of the units in order, then `starts` (`<start>`, or
## nothing), then the blocks of the units in the same order.
struct Linked
  codes: List[Code]
  starts: List[Function]
  numbers: Numbers
end

## A struct of the table. decodable says that JSON.decode may build it, and types then lists its field types in field
## order. defaults, when not empty, has the default of each field in field order, for a key JSON.decode misses.
struct StructDef
  name: String
  fields: List[String]
  decodable: Bool
  types: List[Types.Type]
  defaults: List[FieldDefault] = []
end

## The default of a field as JSON.decode gives it: a constant, an empty List or Map, a variant without a payload by its
## id, or Required for a field without one (or with a default that a missing key already gives, as none).
enum FieldDefault
  Required
  Value(Imm)
  EmptyList
  EmptyMap
  Variant(Int)
end

## One variant of an enum, with the number of its payload items.
struct VariantDef
  name: String
  size: Int
end

## An enum of the table. The variants of all enums are numbered one after the other in table order. decodable says that
## JSON.decode may build it, and types then lists the payload types of all its variants, one variant after the other.
struct EnumDef
  name: String
  variants: List[VariantDef]
  decodable: Bool
  types: List[Types.Type]
end

## An instance of a generic struct that JSON.decode may build (Box[Int]): its name with the type arguments
## (Program.json_list_name), the generic struct, the type, and its field types in field order.
struct InstanceDef
  name: String
  struct_name: String
  type: Types.Type
  types: List[Types.Type]
end

## A source file of the program, in the order the spans refer to it: the canonical path (std/NAME.agc for a standard
## module), the name the bytecode stores it under (the path from the folder of the root file, or `key@version/path` for
## a file of a package) and the text.
struct SourceFile
  file: String
  name: String
  text: String
end

## The lowered program. globals is the number of slots of the module constants, and global_names the linked name of
## the constant of each slot. entry is the index in functions of the
## function the VM starts: `main`, or `<start>` when globals is above zero. The span is the root file's. written maps
## the linker prefix of a std/ module ("@3::") to the alias the program imports it with ("HTTP"), so the bytecode names
## its records and enums as written (HTTP.Download). linked, when there is one, is the program before the join: the
## writer reads it and not functions. Only a program that nothing changes before it is written has it
## (Lowering.lower_for_writer, which leaves functions empty, and lower_roots).
struct Program
  sources: List[SourceFile]
  structs: List[StructDef]
  enums: List[EnumDef]
  instances: List[InstanceDef] = []
  written: Map[String, String] = {}
  functions: List[Function]
  entry: Int
  globals: Int
  span: Source.Span
  global_names: List[String] = []
  roots: List[Root] = []
  linked: Optional[Linked] = none
end

## One root of a program that several share (Lowering.lower_roots): what its own file has, so that the bytes written
## for it run as those of a compile of the root alone. key is the module of the root, span its span and file its
## source. functions are the indexes of the functions the root has alone, and sources those of its source files. entry
## and globals are those of Program. start is its `<start>`, which stands in the place of the program's (`none` when no
## function of the root reads a constant, so the VM starts its `main`), and other the function that stands in the
## place of each function it does not have, which ends the run when something calls it. names has the functions that
## have another name alone. written is Program.written for the imports it reaches.
struct Root
  key: String
  span: Source.Span
  file: Int
  functions: Set[Int]
  sources: Set[Int]
  entry: Int
  globals: Int
  start: Optional[Function]
  other: Function
  names: Map[Int, String]
  written: Map[String, String]
end

def no_numbers() -> Numbers = Numbers(functions: {}, structs: {}, variants: {}, slots: {}, files: {}, names: {})

## True when the source file at index file is a file of the prelude: the functions lowered from it are the prelude
## functions, which the bytecode flags and the VM reports at the call of the user.
def prelude_file?(program: Program, file: Int) -> Bool = program.sources[file].file.start_with?(PRELUDE_PREFIX)

## The constant of a float literal (its value and its text) of the type: a Float32, or else a Float.
def real(number: Float, text: String, type: Types.Type) -> Imm
  return Imm.Float32(text) if Types.is?(type, "Float32")

  Imm.Float(number)
end

## The instruction with no immediate and no builtin name.
def instr(op: String, args: List[Int], file: Int, spans: List[Source.Span]) -> Instr
  Instr(op: op, args: args, imm: Imm.Void, name: "", file: file, spans: spans)
end

## The label with that id.
def label(id: Int, file: Int) -> Instr = Instr(op: "label", args: [id], imm: Imm.Void, name: "", file: file, spans: [])
