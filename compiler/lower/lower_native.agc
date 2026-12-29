## Extern functions: the body of a function of an `extern "library"` block is one call of the Native.call builtin,
## which the VM answers with libffi (vm/ffi.c). Its arguments are the signature string and a List of the parameters:
## "CODES SYMBOL LIBRARY", the codes of Ast.Native, the C name and the library as written (it may hold spaces, so it is
## last). Each resource that the call makes adds two words after SYMBOL, the C name of its free function (&NAME for a
## free_ref: resource, whose function takes the pointer's address) and the resource's name as written: the result's
## first (result code r), then each out resource's (code R) in order, "CODES SYMBOL FREE NAME ... LIBRARY". A compute
## def puts "compute " in front: the VM then runs the call on its compute pool while the task waits. A function with
## out parameters gets from Native.call a List of the record's fields, in order (the C result, unless Void, then each
## out value), and builds its record from it. A struct passed or returned by value gets the index of its record in the
## struct table after its {: "{N:CODES}", so the VM reads and makes the record itself (nested structs too); the parser
## wrote the field codes in the record's field order.
##
## A function of an `extern module "NAME"` block calls a function of a native module (vm/native_module.c) with
## "module TYPES(PARAMS) -> RESULT NAME LIBRARY" (module_signature), "compute " in front for a compute def. A main def
## puts "main " there and is a call of Native.call_main: the VM runs it on the process's main thread, and that import
## tells it, before the run starts, to keep the main thread free for them.
##
## Native.callback(Name, &function) gets the signature of its callback as its first argument: "CODES NAME", the codes
## of Ast.Callback (the result's first) and the callback's name without its module prefix, which the VM shows for the
## resource.

import NativeShape from "../check/native_shape"
import Ast from "../syntax/ast"
import Source from "../syntax/source"
import Types from "../syntax/types"
import Ir from "ir"
import Lowering from "lower_state"

## The function that calls the C function, or LOWER-UNSUPPORTED when it has more parameters than the VM takes. structs
## and enums are the program's struct and enum declarations by name. The signature has the numbers of the structs and
## enums that cross in its text, which the join leaves as they are.
def lower(
  cx: Lowering.Cx,
  names: Map[String, String],
  function: Ast.FunctionDecl,
  native: Ast.Native,
  structs: Map[String, Ast.StructDecl],
  enums: Map[String, Ast.EnumDecl],
) -> Result[Lowering.Named]
  span = function.span
  count = function.params.size
  if count > MAX_PARAMS
    return error(Lowering.unsupported(cx, "extern functions with more than #{MAX_PARAMS} parameters", span))
  end

  kind = native.mode
  if kind != ""
    kind += " "
  end

  builtin = NATIVE_CALL
  if native.mode == "main"
    builtin = NATIVE_CALL_MAIN
  end

  signature = ""
  if native.module
    text = try module_signature(cx, function, native, structs, enums)
    signature = kind + text
  else
    codes = try indexed_codes(cx, function, native, structs)
    words = [native.symbol]
    if native.free != ""
      words = words.concat([native.free, native.resource])
    end

    for out in native.outs
      words = words.concat([out.free, out.name])
    end

    signature = "#{kind}#{codes} #{words.join(" ")} #{native.library}"
  end

  body = [
    Ir.instr("step", [], 0, [span]),
    Ir.Instr(op: "const", args: [count], imm: Ir.Imm.Text(signature), name: "", file: 0, spans: [span]),
    Ir.instr("list", [count + 1, 0, count], 0, [span]),
    Ir.Instr(
      op: "call-builtin",
      args: [count, 2],
      imm: Ir.Imm.Void,
      name: builtin,
      file: 0,
      spans: [span, span, span],
    ),
  ]

  slots = count + 2
  if record?(native)
    info = cx.structs[function.result.name]
    fields = info.fields.size
    # The fields go to count+1 .. count+fields, read with the index in the register after them.
    position = count + 1 + fields
    field = 0
    while field < fields
      body = body.push(
        Ir.Instr(op: "const", args: [position], imm: Ir.Imm.Int(field), name: "", file: 0, spans: [span]),
      )

      body = body.push(Ir.instr("list-get", [count + 1 + field, count, position], 0, [span]))
      field += 1
    end

    made = Ir.Instr(
      op: "struct",
      args: [count, count + 1, 0],
      imm: Ir.Imm.Void,
      name: names.get(function.result.name, function.result.name),
      file: 0,
      spans: [span],
    )

    body = body.push(made)
    slots = position + 1
  end

  body = body.push(Ir.instr("return", [count], 0, [span]))
  name = names[function.name]
  made = Ir.Function(name: name, params: count, captures: 0, slots: slots, body: body, file: 0, span: span)
  ok(Lowering.Named(function: made, files: [names[cx.file]]))
end

## The signature of a callback of an extern block that Native.callback gets: "CODES NAME".
def callback_signature(decl: Ast.ResourceDecl) -> String
  case decl.callback
    some(callback) -> "#{callback.codes} #{Types.display_name(decl.name)}"
    none -> ""
  end
end

## The layout code of the C struct of this name with the index of each struct after its {, "{N:CODES}" as in a
## signature, for Native.size_of, get_struct and put_struct: the VM lays it out as it lays out a struct argument.
def struct_layout(cx: Lowering.Cx, name: String, structs: Map[String, Ast.StructDecl]) -> Result[String]
  decl = structs[name]
  indexed(cx, decl.layout, nested_structs(name, structs), name, decl.span)
end

private

## The builtin of every native call, the one of a main def, and the most parameters the VM takes for one
## (AGC_FFI_MAX_PARAMS in vm/ffi_os.h).
NATIVE_CALL = "Native.call"
NATIVE_CALL_MAIN = "Native.call_main"
MAX_PARAMS = 64

# The signature of a function of a native module, after any "compute " or "main ": "module TYPES(PARAMS) -> RESULT NAME
# LIBRARY". PARAMS and RESULT, and the shape of each user type, come from NativeShape.of_function, which std/analysis
# lists for code generators too: the module's table must have them byte for byte. TYPES has one {S<index>=SHAPE} or
# {E<index>=SHAPE} for each struct or enum that crosses, in the order the walk meets them: its index in the table of
# structs or enums, and its shape; and one {R=Name} for each resource, which the module's resource table must have.
# NAME is the def's name and LIBRARY the module's name as written (it may hold spaces, so it is last).
def module_signature(
  cx: Lowering.Cx,
  function: Ast.FunctionDecl,
  native: Ast.Native,
  structs: Map[String, Ast.StructDecl],
  enums: Map[String, Ast.EnumDecl],
) -> Result[String]
  found = NativeShape.of_function(cx.types, function, structs, enums)
  return error(Lowering.internal(cx, found.message, function.span)) if !found.ok?

  signature = found.unwrap!
  blocks: List[String] = []
  for crossing in signature.crossings
    if crossing.tag == NativeShape.STRUCT
      blocks = blocks.push("{S#{cx.structs[crossing.name].index}=#{crossing.shape}}")
    elsif crossing.tag == NativeShape.ENUM
      blocks = blocks.push("{E#{cx.enums[crossing.name]}=#{crossing.shape}}")
    else
      blocks = blocks.push("{R=#{Types.display_name(crossing.name)}}")
    end
  end

  ok("module #{blocks.join("")}#{signature.text} #{native.symbol} #{native.library}")
end

# Whether the function has out parameters: one of the codes is a capital (no other code holds one).
def record?(native: Ast.Native) -> Bool
  native.codes.split("").any? do |code: String| "ABCDEFGHIJKLMNOPQRSTUVWXYZ".include?(code) end
end

# The codes of the signature with the index of each struct after its {. The structs come in the order of their {: the C
# result's (the field result of the record of a function with out parameters), then each parameter's, each one before
# the structs of its fields. LOWER-INTERNAL when they do not match the codes.
def indexed_codes(
  cx: Lowering.Cx,
  function: Ast.FunctionDecl,
  native: Ast.Native,
  structs: Map[String, Ast.StructDecl],
) -> Result[String]
  pieces = native.codes.split("{")
  return ok(native.codes) if pieces.size == 1

  result = function.result.name
  if record?(native)
    first = structs[result].fields[0]
    result = ""
    if first.name == "result"
      result = first.type.name
    end
  end

  names = nested_structs(result, structs)
  for param in function.params
    names = names.concat(nested_structs(param.type.name, structs))
  end

  indexed(cx, native.codes, names, function.name, function.span)
end

# The codes with the index of the struct names, in order, after each {; LOWER-INTERNAL when they do not match.
def indexed(cx: Lowering.Cx, codes: String, names: List[String], owner: String, span: Source.Span) -> Result[String]
  pieces = codes.split("{")
  if names.size != pieces.size - 1
    return error(Lowering.internal(cx, "the structs of #{owner} do not match its codes", span))
  end

  out = pieces[0]
  at = 1
  for name in names
    out += "{#{cx.structs[name].index}:#{pieces[at]}"
    at += 1
  end

  ok(out)
end

# The struct of this name, then the structs of its fields in order, each before its own; none when it is not a struct.
def nested_structs(name: String, structs: Map[String, Ast.StructDecl]) -> List[String]
  return [] if !structs.has_key?(name)

  names = [name]
  for field in structs[name].fields
    names = names.concat(nested_structs(field.type.name, structs))
  end

  names
end
