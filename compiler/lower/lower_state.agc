## The state of the lowering (a state that is passed and returned, not mutated): what is
## fixed for the run (Cx), what changes while one function is lowered (Fx), and the small operations on them that every
## part of the lowering uses. A lowering function takes Cx and Fx and returns the new Fx with its register (Out), or
## fails with a packed LOWER- diagnostic (diagnostics/problem.agc), so `try` stops at the first one.

import State from "../check/check_state"
import Defaults from "../check/defaults"
import Diag from "../diagnostics/diagnostic"
import Failure from "../diagnostics/problem"
import Ast from "../syntax/ast"
import Source from "../syntax/source"
import Types from "../syntax/types"
import Ir from "ir"
import Names from "lower_names"
import {VARIANT_CONST} from "lower_tables"

## The ops that write only R[a], after reading every operand, so R[a] may be an operand.
DESTINATION_OPS = Set.new([
  "move", "const", "global", "add-i", "sub-i", "mul-i", "div-i", "mod-i", "neg-i", "not", "lt-i", "le-i", "eq", "ne",
  "add-f", "sub-f", "mul-f", "div-f", "neg-f", "lt-f", "le-f", "add-u", "sub-u", "mul-u", "div-u", "mod-u", "lt-u",
  "le-u", "concat", "to-text", "list", "list-len", "list-get", "struct", "field", "enum", "is-variant", "payload",
  "same", "map", "map-get", "struct-with",
])

## The name in a `closure` of a block of the same unit; its argument is the number of the block there.
BLOCK_NAME = "#block"

## The name in a `const` of a type before the join (emit_type).
TYPE_CONST = "type"

## A struct of the program as the lowering reads it: its index in the struct table, its fields in order, and the
## position of each field.
struct StructInfo
  index: Int
  fields: List[String]
  positions: Map[String, Int]
end

## What a read of a module constant becomes: the literal itself, or a read of the slot of the Globals table.
enum Read
  Literal(Ir.Imm)
  Slot
end

## A function with default values, as a call site needs it: its shape, its parameters (the defaults are expressions of
## the file that declares it) and that file. The default is lowered with the instructions in that file, because its
## spans and the names in it belong there.
struct Fill
  shape: Defaults.Shape
  params: List[Ast.Param]
  file: String
end

## The field defaults of a struct, as a construction needs them: the expression of each field that has one, by field
## name, and the file that declares the struct. Like a parameter default, a field default is lowered with the
## instructions in that file, because its spans and the names in it belong there.
struct FieldFill
  values: Map[String, Ast.Expr]
  file: String
end

## A lowered function before the join (lower_join.agc), which puts in the numbers of the program: an instruction holds
## the stable name (lower_names.agc) of a function, struct, variant or constant in `name`, not its number (emit_named),
## and the number of a file is the place of its key in `files`, the function's own first. callees are the functions and
## blocks that the instructions name, and reads the constants. The numbers of structs and enums in the signature of a
## native function are still those of the program (lower_keep.agc).
struct Named
  function: Ir.Function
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

## What the body of a function or the initializer of a constant says for the plan of the constants (lower_const.agc):
## its name, the constants it reads and the functions of the program it calls. A template stands for its instances. It
## is read off the tree, since the plan says which constants of a session are lowered at all. Named has what the code
## names instead: also what the defaults and the blocks bring in, which a test group must load.
struct Body
  name: String
  reads: List[String]
  calls: List[String]
end

## A constant of a module. literal is its value when it is one scalar literal, which its reads write in place; unit is
## the lowered initializer of any other, or `none` when nothing builds it and it does not lower.
struct Constant
  body: Body
  literal: Optional[Ir.Imm]
  unit: Optional[Unit] = none
end

## What a module gives to the program it is in. It depends on the text of the module, on whether it was read as a test
## file (which has a generated `main`), on the last part of its path (in the names of its blocks) and on what its code
## takes from the modules it names (shapes, scalar constants, defaults), not on the rest of the program: every name is
## stable. The tables of the program are made from the parts of its modules (lowering.agc).
##
## functions and units are its functions in order, constants its constants in order, and regexes the constants of the
## regex literals of its functions. used are the builtin structs and enums that it needs in the type tables. type_names
## are the types it uses as a value, and targets and constant_targets the JSON targets of its functions and of its
## constants. prelude are the prelude functions it calls: which ones, and not the order in the program, which is that
## of the check (prelude_files.agc). aliases maps the key of each std/ module that a file of the project imports to the
## first alias of the import.
struct Part
  key: String
  functions: List[Body]
  units: List[Unit] = []
  constants: List[Constant]
  regexes: List[Constant]
  used: List[String]
  type_names: List[String]
  targets: List[Types.Type]
  constant_targets: List[Types.Type]
  prelude: List[String] = []
  aliases: Map[String, String]
end

## What is fixed while the program is lowered. types and resolved are those of the checker. user_types maps a struct or
## enum name (the program's and the builtin ones it uses) to "Struct" or "Enum"; structs the struct info by name; enums
## the index of each enum in the table, by name; variants the id of "Enum.Variant"; json_types the structs JSON.decode
## may build; layouts the layout code of each C struct of an extern block ("{N:CODES}", lower_native.agc) and the
## signature of each callback ("CODES NAME", Native.callback_signature), by name; functions the index of each declared
## function; bodies the prelude function each call of a prelude builtin runs, by id of the call (prelude_files.agc);
## step_tries the `try` nodes in the blocks of Lazy methods, which lower to try-step; flat_safe the `&.` nodes whose
## member is an Optional; fills the functions that have default values, by name; field_fills the structs that have
## fields with a default, by name; reads what a constant read becomes; slots the parameter of each argument of a call
## with named arguments, by id of the call (Ast.Call.slots). file is the file of the function being lowered. built
## holds the checked copies of each `T.build`, by its id (State.St.built). expression lowers an expression, block
## lowers a block as a function, case_value lowers a case that gives a value, and build_value a `T.build`: the cycles
## between expressions, statements and blocks go through these fields, because a module cannot import one that imports
## it.
struct Cx
  types: List[Types.Type]
  resolved: Map[Int, State.Resolved]
  user_types: Map[String, String]
  structs: Map[String, StructInfo]
  enums: Map[String, Int]
  variants: Map[String, Int]
  json_types: Set[String]
  layouts: Map[String, String]
  functions: Map[String, Int]
  bodies: Map[Int, String]
  instance_at: Map[Int, String] = {}
  step_tries: Set[Int]
  flat_safe: Set[Int]
  slots: Map[Int, List[Int]]
  fills: Map[String, Fill]
  field_fills: Map[String, FieldFill]
  reads: Map[String, Read]
  file: String
  expression: Fn[Cx, Fx, Ast.Expr, Int, Bool, Bool, Result[Out]]
  block: Fn[Cx, Fx, Ast.BlockLit, List[String], Result[Fx]]
  case_value: Fn[Cx, Fx, Ast.CaseStmt, Int, Result[Out]]
  build_value: Fn[Cx, Fx, Ast.MethodCall, Int, Result[Out]]
  built: Map[Int, State.Built] = {}
  host_functions: Map[String, String] = {}
end

## What changes while a function is lowered: the code so far (in order), the next free register and the highest one
## used, the names in scope with their registers (one persistent Map: a scope is a snapshot of it), the number of
## labels made, the labels `next` and `break` jump to (-1 outside a loop), the instructions to put after the next
## statement's `step` (the read of the element of a `for`), the files of the instructions (Named.files) and the place
## there of the current one, and, shared with the blocks lowered inside it, the block functions made so far in the unit
## by their number, and the next number. callees and reads are those of Named, and names maps a linked name to its
## stable name.
struct Fx
  code: List[Ir.Instr]
  next: Int
  high: Int
  vars: Map[String, Int]
  labels: Int
  loop_next: Int
  loop_exit: Int
  pending: List[Ir.Instr]
  # The out-of-line code after the function's own (trap): the `no-match` of each case that may match no arm.
  traps: List[Ir.Instr]
  file: Int
  files: List[String]
  blocks: Map[Int, Named]
  block_count: Int
  callees: List[Callee]
  reads: List[String]
  names: Map[String, String]
end

## The result of lowering an expression: the new state and the register that holds the value.
struct Out
  fx: Fx
  slot: Int
end

## The state at the start of a function in the file: nothing emitted, no names, no registers.
def fresh(names: Map[String, String], file: String, blocks: Map[Int, Named], block_count: Int) -> Fx
  Fx(
    code: [],
    next: 0,
    high: 0,
    vars: {},
    labels: 0,
    loop_next: -1,
    loop_exit: -1,
    pending: [],
    traps: [],
    file: 0,
    files: [names[file]],
    blocks: blocks,
    block_count: block_count,
    callees: [],
    reads: [],
    names: names,
  )
end

## The failure of a form the VM does not support: LOWER-UNSUPPORTED "the VM does not support WHAT yet".
def unsupported(cx: Cx, what: String, span: Source.Span) -> String
  message = "the VM does not support #{what} yet"
  Failure.pack(Failure.problem(cx.file, "", "LOWER-UNSUPPORTED", message, span, Diag.Help.NoHelp))
end

## The failure for a program the lowering cannot make sense of.
def internal(cx: Cx, message: String, span: Source.Span) -> String
  Failure.pack(Failure.problem(cx.file, "", "LOWER-INTERNAL", message, span, Diag.Help.NoHelp))
end

## The state with an instruction emitted. The spans are those the VM reports an error or a stack frame at.
def emit(fx: Fx, op: String, args: List[Int], spans: List[Source.Span]) -> Fx
  fx.with(code: fx.code.push(Ir.instr(op, args, fx.file, spans)))
end

## The state with a `no-match` on register value at label id, out of line: lower_function puts it after the function's
## code, with a `return` after it, as a function ends with one.
def trap(fx: Fx, id: Int, value: Int, span: Source.Span) -> Fx
  code = [
    Ir.label(id, fx.file),
    Ir.instr("no-match", [value], fx.file, [span]),
    Ir.instr("return", [value], fx.file, [span]),
  ]

  fx.with(traps: fx.traps.concat(code))
end

## The state with an instruction that has one span.
def emit_at(fx: Fx, op: String, args: List[Int], span: Source.Span) -> Fx
  fx.with(code: fx.code.push(Ir.instr(op, args, fx.file, [span])))
end

## The state with the value of register from also in register to. When from is a temporary (temporary) that the last
## instruction wrote, that instruction writes to instead: no label follows it, so every path to here ran it. In a chain
## of fields (a.b.c) the reads before it write to as well; the walk back stops at the first instruction that is not a
## `field` writing from, such as the call in f().members, which keeps its window.
def move_value(fx: Fx, to: Int, from: Int, temporary: Bool, span: Source.Span) -> Fx
  code = fx.code
  last = code.size - 1
  if temporary and last >= 0
    if DESTINATION_OPS.include?(code[last].op) and code[last].args[0] == from
      while chained?(code, last, from)
        code = code.set(last, code[last].with(args: [to, to, code[last].args[2]]))
        last -= 1
      end

      return fx.with(code: code.set(last, code[last].with(args: code[last].args.set(0, to))))
    end
  end

  emit_at(fx, "move", [to, from], span)
end

## The state with an instruction that names an entry of a table of the program. Where the number of the entry goes,
## args has 0, or what to add to it.
def emit_named(fx: Fx, op: String, args: List[Int], name: String, spans: List[Source.Span]) -> Fx
  named = fx.names.get(name, name)
  made = Ir.Instr(op: op, args: args, imm: Ir.Imm.Void, name: named, file: fx.file, spans: spans)
  fx.with(code: fx.code.push(made))
end

## `emit_named` for a call or a `closure`; block is the number of the block, or 0 for a function.
def emit_callee(fx: Fx, op: String, base: Int, name: String, block: Int, spans: List[Source.Span]) -> Fx
  callee = Callee(name: fx.names.get(name, name), block: block)
  emit_named(fx.with(callees: fx.callees.push(callee)), op, [base, block], name, spans)
end

## `emit_named` for the read of a module constant.
def emit_read(fx: Fx, dst: Int, name: String, span: Source.Span) -> Fx
  emit_named(fx.with(reads: fx.reads.push(fx.names.get(name, name))), "global", [dst, 0], name, [span])
end

## The state with a `const` of the type of a JSON target or a codec, which the join turns into what the VM finds it by.
def emit_type(fx: Fx, dst: Int, type: Types.Type, span: Source.Span) -> Fx
  imm = Ir.Imm.Type(Names.renamed(type, fx.names))
  made = Ir.Instr(op: "const", args: [dst], imm: imm, name: TYPE_CONST, file: fx.file, spans: [span])
  fx.with(code: fx.code.push(made))
end

## The state with the next instructions in another file, whose default is lowered here. The caller puts `file` back.
def in_file(fx: Fx, file: String) -> Fx
  key = fx.names[file]
  found = fx.files.find_index { |held: String| held == key }
  return fx.with(file: found.unwrap!) if found.some?

  fx.with(files: fx.files.push(key), file: fx.files.size)
end

## The state with a `step` for a node.
def step(fx: Fx, span: Source.Span) -> Fx = fx.with(code: fx.code.push(Ir.instr("step", [], fx.file, [span])))

## The state with a `const` of a value.
def emit_const(fx: Fx, dst: Int, value: Ir.Imm, span: Source.Span) -> Fx
  made = Ir.Instr(op: "const", args: [dst], imm: value, name: "", file: fx.file, spans: [span])
  fx.with(code: fx.code.push(made))
end

## The state with a `const` of a variant id, which is the name "Enum.Variant" until the join. VARIANT_CONST marks it as
## an id, so a program that renumbers its variants (a session's image) renumbers this one too.
def emit_variant_const(fx: Fx, dst: Int, variant: String, span: Source.Span) -> Fx
  made = Ir.Instr(
    op: "const",
    args: [dst],
    imm: Ir.Imm.Text(fx.names.get(variant, variant)),
    name: VARIANT_CONST,
    file: fx.file,
    spans: [span],
  )

  fx.with(code: fx.code.push(made))
end

## The state with a `call-builtin` of a name and the number of its arguments. spans is the call's span and then each
## argument's.
def emit_builtin(fx: Fx, base: Int, name: String, count: Int, spans: List[Source.Span]) -> Fx
  made = Ir.Instr(op: "call-builtin", args: [base, count], imm: Ir.Imm.Void, name: name, file: fx.file, spans: spans)
  fx.with(code: fx.code.push(made))
end

## The state with a label placed here.
def place(fx: Fx, id: Int) -> Fx = fx.with(code: fx.code.push(Ir.label(id, fx.file)))

## The state with a new label id; the id is labels - 1 of the result.
def new_label(fx: Fx) -> Fx = fx.with(labels: fx.labels + 1)

## The state with one more register taken; the register is next - 1 of the result.
def alloc(fx: Fx) -> Fx
  next = fx.next + 1
  high = fx.high
  if next > high
    high = next
  end

  fx.with(next: next, high: high)
end

## The first register of a call's window, whose result is wanted in want: want itself when it is the last register
## taken, since the registers above it are free and the value it holds is never read again, else a new register.
def window(fx: Fx, want: Int) -> Out
  return Out(fx: fx, slot: want) if want >= 0 and want == fx.next - 1

  taken = alloc(fx)
  Out(fx: taken, slot: taken.next - 1)
end

## The register to compute into: want when there is one (a register of 0 or more), else a new one.
def target(fx: Fx, want: Int) -> Out
  return Out(fx: fx, slot: want) if want >= 0

  taken = alloc(fx)
  Out(fx: taken, slot: taken.next - 1)
end

## The state after a value is in dst: the registers go back to saved when the caller gave a register to fill (want),
## else only dst stays taken.
def release(fx: Fx, saved: Int, want: Int, dst: Int) -> Fx
  return fx.with(next: saved) if want >= 0

  fx.with(next: dst + 1)
end

## The register of a name in scope, or -1.
def lookup(fx: Fx, name: String) -> Int = fx.vars.get(name, -1)

## The type the checker recorded for an expression (Unknown when none).
def type_of(cx: Cx, expr: Ast.Expr) -> Types.Type = cx.types[Ast.expr_id(expr)]

## The type of an expression, or the type a TypedTarget carries.
def static_type(cx: Cx, expr: Ast.Expr) -> Types.Type
  case expr
    Ast.Expr.Typed(node) -> node.type
    _ -> type_of(cx, expr)
  end
end

## True when the VM has a representation for values of the type.
def vm_type?(cx: Cx, type: Types.Type) -> Bool
  case type
    Types.Type.List(item) -> vm_type?(cx, item)
    Types.Type.Map(_, value) -> vm_type?(cx, value)
    Types.Type.ATS(_, value) -> vm_type?(cx, value)
    Types.Type.Set(_) -> true
    Types.Type.Result(item) -> Types.is?(item, "Void") or vm_type?(cx, item)
    # An Optional is a value of the builtin enum Optional (Program.OPTIONAL).
    Types.Type.Optional(item) -> cx.user_types.get("Optional", "") == "Enum" and vm_type?(cx, item)
    Types.Type.Task(item) -> Types.is?(item, "Void") or vm_type?(cx, item)
    Types.Type.Channel(item) -> vm_type?(cx, item)
    Types.Type.Address(item) -> vm_type?(cx, item)
    Types.Type.Lazy(item) -> vm_type?(cx, item)
    # A codec is a Codec.Info record at run time (T.codec).
    Types.Type.Codec(_) -> true
    Types.Type.Struct(name, _) -> cx.user_types.get(name, "") == "Struct"
    Types.Type.Enum(name, _) -> cx.user_types.get(name, "") == "Enum"
    Types.Type.Fn(params, result) -> fn_type?(cx, params, result)
    # The checker makes an opaque type only from OPAQUE_TYPES (a builtin handle, Test.Case, C.Pointer) or a resource of
    # an extern block (cx.resources): the VM has them all.
    Types.Type.Opaque(_) -> true
    # The narrow integer types are Ints at run time.
    Types.Type.Int -> true
    Types.Type.Int8 -> true
    Types.Type.Int16 -> true
    Types.Type.Int32 -> true
    Types.Type.UInt8 -> true
    Types.Type.UInt16 -> true
    Types.Type.UInt32 -> true
    Types.Type.UInt64 -> true
    Types.Type.Float32 -> true
    Types.Type.Float -> true
    Types.Type.Bool -> true
    Types.Type.Nil -> true
    Types.Type.String -> true
    Types.Type.Range -> true
    Types.Type.Bytes -> true
    Types.Type.Json -> true
    # A type variable stands for a value of the VM: the functions of the prelude are written for any type, and so is
    # a generic function of the program (its body is checked once, whatever the type argument), and the default of a
    # field of a generic struct (`items: List[T] = []`), which the checker types with the variable. No other variable
    # reaches the lowering: a use of a generic struct, enum or function has its arguments put in, and a builtin
    # signature is instantiated at each call.
    Types.Type.Var(_) -> true
    _ -> false
  end
end

## Fails with LOWER-UNSUPPORTED unless the expression has a type the VM can hold. void allows Void; type is the type to
## test (the checker's, or a TypedTarget's).
def require_type(cx: Cx, expr: Ast.Expr, void: Bool, type: Types.Type) -> Result[Bool]
  return ok(true) if vm_type?(cx, type) or (void and Types.is?(type, "Void"))

  what = "this expression"
  if !Types.unknown?(type)
    what = "values of type #{Types.to_text(type)}"
  end

  error(unsupported(cx, what, Ast.expr_span(expr)))
end

private

# True when the instruction at reads a field of slot and the one before it is a `field` that writes slot.
def chained?(code: List[Ir.Instr], at: Int, slot: Int) -> Bool
  return false if at == 0 or code[at].op != "field" or code[at].args[1] != slot

  code[at - 1].op == "field" and code[at - 1].args[0] == slot
end

def fn_type?(cx: Cx, params: List[Types.Type], result: Types.Type) -> Bool
  for param in params
    return false if !vm_type?(cx, param)
  end

  Types.is?(result, "Void") or vm_type?(cx, result)
end
