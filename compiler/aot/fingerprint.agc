## What ties a library to a program: the SHA-256 of the code that its kernels are made from, with the version of
## Agentica, whose translator may write other C, and what finds the function of each. An edit of a comment, or of a
## function that no kernel calls, changes nothing. vm/agentica_aot.h ("Loading") has the layout, and vm/aot_library.c
## makes the same from the loaded program.

import Wire from "../bytecode/bytecode_bytes"
import {OPCODES, PAIR_OPS} from "../bytecode/bytecode_tables"
import Ir from "../lower/ir"
import {prelude_name} from "../syntax/prelude_name"
import Types from "../syntax/types"
import Kernel from "kernel"

## What finds a function in the table: the hash of its name, and how many functions with that name are between the key
## before and this one.
struct Key
  name: Int
  skipped: Int
end

## The hash of the kernels of the functions `entered`. kernels has them and all that they call.
def of(program: Ir.Program, kernels: Map[Int, Kernel.Kernel], entered: List[Int], version: String) -> Bytes
  parts = [text(version), number(entered.size)]
  order = entered
  places: Map[Int, Int] = {}
  for index in entered
    places = places.put(index, places.size + 1)
  end

  at = 0
  while at < order.size
    for piece in pieces(program, kernels[order[at]])
      parts = parts.push(piece.bytes)
      next if piece.callee.none?

      callee = piece.callee.unwrap!
      if !places.has_key?(callee)
        order = order.push(callee)
        places = places.put(callee, order.size)
      end

      parts = parts.push(number(places[callee]))
    end

    at += 1
  end

  OpenSSL.Digest.sha256(Bytes.concat(parts))
end

## The keys of the functions `entered`, which rise.
def keys(program: Ir.Program, entered: List[Int]) -> List[Key]
  found: List[Key] = []
  from = 0
  for index in entered
    name = Types.display_name(program.functions[index].name)
    skipped = (from...index).to_a.count do |at: Int| named?(program.functions[at].name, name) end
    found = found.push(Key(name: name_hash(name), skipped: skipped))
    from = index + 1
  end

  found
end

private

# Bytes of a function, and the function whose place comes after them.
struct Piece
  bytes: Bytes
  callee: Optional[Int] = none
end

def named?(linked: String, name: String) -> Bool = linked.end_with?(name) and Types.display_name(linked) == name

def name_hash(name: String) -> Int
  hash = 0
  for byte in name.bytes.to_a
    hash = (hash * 16_777_619 + byte) % 4_294_967_296
  end

  hash
end

def pieces(program: Ir.Program, kernel: Kernel.Kernel) -> List[Piece]
  found: List[Piece] = []
  parts = [number(kernel.function.params), number(kernel.function.slots), number(kernel.code.size)]
  for placed in kernel.code
    instr = placed.instr
    args = instr.args
    parts = parts.push(number(OPCODES[instr.op]))
    case instr.op
      "step" -> parts = parts.push(number(placed.count)).push(number(0))
      "jump" -> parts = parts.push(number(0)).push(number(kernel.labels[args[0]]))
      "jump-if-false", "jump-if-true" -> parts = parts.push(number(args[0])).push(number(kernel.labels[args[1]]))
      "const" -> parts = parts.push(number(args[0])).push(constant(instr.imm))
      "call-builtin" -> parts = parts.push(number(args[0])).push(text(instr.name))
      "call", "tail-call" ->
        parts = parts.push(number(args[0]))
        name = program.functions[args[1]].name
        if name.start_with?(prelude_name(""))
          parts = parts.push(number(0)).push(text(Types.display_name(name)))
        else
          found = found.push(Piece(bytes: Bytes.concat(parts), callee: some(args[1])))
          parts = []
        end

      "return", "no-match" -> parts = parts.push(number(args[0])).push(number(0))
      _ ->
        third = 0
        if args.size > 2 and !PAIR_OPS.include?(instr.op)
          third = args[2]
        end

        parts = parts.push(number(args[0])).push(number(args[1] + third * 65_536))
    end
  end

  found.push(Piece(bytes: Bytes.concat(parts)))
end

# The tags of agc_tag in vm/value.h.
def constant(imm: Ir.Imm) -> Bytes
  case imm
    Ir.Imm.Bool(flag) ->
      word = 0
      if flag
        word = 1
      end

      Bytes.concat([number(2), number(word), number(0)])
    Ir.Imm.Int(value) -> number(3) + Bytes.from_list(Wire.i64(value)).unwrap!
    Ir.Imm.Float(value) -> number(4) + Bytes.from_list(Wire.f64(value)).unwrap!
    # Void: Fit lets no other constant through.
    _ -> Bytes.concat([number(0), number(0), number(0)])
  end
end

def text(value: String) -> Bytes = number(value.bytesize) + value.bytes

def number(value: Int) -> Bytes = Bytes.from_list(Wire.u32(value)).unwrap!
