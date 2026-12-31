## The entry of one module: what it gives to a program (Lowering.Part) with its code encoded alone (Unit.Unit), as
## bytes that a later compile can read. It holds no number of the program: names stand for functions, types and
## constants, and a mark stands for each file that a span is in, which `spans` turns into the number of the file in the
## program.
##
## The bytes are a head of three lines (the format, the key, the sizes of the three pieces and the SHA-256 of all
## three), then the facts as JSON, the code of the functions, and the spans, each as five characters of UTF-32: the
## mark of its file, the line and the column of its start, and those of its end. The functions and the constants that a
## function names are in the values of its holes.
##
## `write` refuses a module with a name that only this program gives (`check_stable`), so it has no entry.
##
## `read` refuses with an error, which a caller takes as if there were no entry. The digest finds accidents and is no
## signature. `read` checks the sizes, the numbers and the order that the join relies on. It does not check:
## - what the facts say (the key of the module, reads and calls, used and type names, prelude, aliases) nor `shared`,
##   which only a wrong entry with a right digest can have wrong;
## - that the program has what the entry names. The caller asks `check_names` for that, and what gets past it fails in
##   Writer.write_units. Both are a miss: the caller compiles again with no entries and never shows that error;
## - what an instruction does with its operands and whether a span is in the text of its file, as the loader of the VM
##   does.

import Ir from "../lower/ir"
import Names from "../lower/lower_names"
import Ref from "../lower/lower_ref"
import Lowering from "../lower/lower_state"
import Source from "../syntax/source"
import Types from "../syntax/types"
import Function from "bytecode_function"
import Spans from "bytecode_spans"
import {FORMAT_VERSION, MAX_U16} from "bytecode_tables"
import Unit from "bytecode_unit"

## The format of an entry. Add one when a struct below, or a type in one, changes shape or meaning. The version of the
## bytecode format is in the head beside it. The key must have the identity of the compiler, since another one may give
## the same module other code: that is the duty of the caller.
FORMAT = 3

## A module to write: its part, the code of its functions, and that of each constant that is no literal, in the order
## of the part, and what its stub may lack of its functions.
struct Module
  part: Lowering.Part
  code: Unit.Unit
  constants: List[Unit.Unit]
  signatures: List[Signature] = []
end

## What the C of a kernel depends on and the code of a function does not say, by its stable name: whether it is marked
## `@Native`, and why no function with its parameters and result has C (aot/marks.agc).
struct Signature
  name: String
  marked: Bool
  unfit: Optional[String]
end

## An entry that was read: the part, with no units, and the code of its functions and of its constants, by name.
struct Entry
  part: Lowering.Part
  code: Code
  constants: Map[String, Code]
  files: List[String]
  spans: String
  signatures: List[Signature]
end

## The code of a unit that was read. spans is the place of its first span in the entry, and shared the runs of
## Unit.Unit.common.
struct Code
  functions: List[Function.Encoded]
  blocks: List[Function.Encoded]
  values: List[Function.Value]
  starts: List[Int]
  shared: List[Int]
  spans: Int
end

## The spans of an entry with the numbers of a program. whole is false when the program lacks one of the files.
struct Numbered
  spans: Bytes
  whole: Bool
end

## The bytes of the entry. key is the caller's, one line of text, and files has the stable name of each file of the
## program by its number. An error means that this module gets no entry, and the caller goes on.
def write(key: String, module: Module, files: List[String]) -> Result[Bytes]
  return error("the key of an entry is one line") if key.include?("\n")

  units = [module.code].concat(module.constants)
  marked = try with_marks(Bytes.concat(units.map do |unit: Unit.Unit| unit.spans end), files)
  held = Held(
    facts: facts_of(module.part),
    files: marked.files,
    code: try held_unit(module.code),
    constants: try all(module.constants.map do |unit: Unit.Unit| held_unit(unit) end),
    signatures: module.signatures,
  )

  try check_facts(held)
  try check_stable(held)
  try span_count(try marked.spans.decode("utf-32le"), marked.files)
  code = units.flat_map do |unit: Unit.Unit|
    unit.functions.concat(unit.blocks).map do |encoded: Function.Encoded| encoded.code end
  end

  facts = JSON.encode(held).bytes
  body = Bytes.concat([facts].concat(code).push(marked.spans))
  sizes = [facts.length, body.length - facts.length - marked.spans.length, marked.spans.length]
  ok(head(key, sizes, body) + body)
end

## The entry in the bytes, or an error when they are not an entry of this format with this key.
def read(key: String, data: Bytes) -> Result[Entry]
  start = "#{head_start(key)}\n".bytes.length
  stop = data.index(10, start).unwrap_or(0)
  return error(bad("the head")) if stop > start + HEAD_LINE or stop < start

  sizes = try sizes_of(data.slice(start, stop - start))
  body = data.drop(stop + 1)
  if sizes.any? { |size: Int| size < 0 or size > body.length } or sizes.sum != body.length
    return error(bad("the sizes"))
  end

  return error(bad("the digest")) if head(key, sizes, body) != data.take(stop + 1)

  held = try JSON.decode(try String.from_bytes(body.take(sizes[0])), Held, strict: true)
  try check_facts(held)
  code = body.slice(sizes[0], sizes[1])
  text = try body.drop(sizes[0] + sizes[1]).decode("utf-32le")
  count = try span_count(text, held.files)
  units = try codes_of([held.code].concat(held.constants), code, count)
  constants: Map[String, Code] = {}
  for unit in units.drop(1)
    constants = constants.put(unit.functions[0].function.name, unit)
  end

  ok(
    Entry(
      part: part_of(held.facts),
      code: units[0],
      constants: constants,
      files: held.files,
      spans: text,
      signatures: held.signatures,
    ),
  )
end

## The part of an entry with a unit for each function and each constant that has code: the names, and no instructions.
## Only the function of a constant has its place, which `<start>` takes (Lowering.lower_kept).
def part(entry: Entry) -> Result[Lowering.Part]
  part = entry.part
  functions = entry.code.functions.map do |encoded: Function.Encoded| bare(part.key, encoded.function) end
  # The constants come last in the spans.
  first = entry.code.spans + entry.code.starts[entry.code.starts.size - 1]
  spans = try entry.spans.slice(first * 5, entry.spans.length - first * 5).encode("utf-32le")
  constants: Map[String, Ir.Unit] = {}
  for name in entry.constants.keys
    code = entry.constants[name]
    encoded = code.functions[0]
    place = Spans.at(spans, code.spans - first + code.starts[encoded.own])
    constants = constants.put(name, bare(part.key, encoded.function.with(span: place.span)))
  end

  ok(
    part.with(
      units: functions,
      constants: with_units(part.constants, constants),
      regexes: with_units(part.regexes, constants),
    ),
  )
end

## An error when the entry names a declaration that is not in `names`, which has those of the program by stable name:
## the join would leave such a name as it is.
def check_names(entry: Entry, names: Map[String, String]) -> Result[Void]
  values = entry.code.values.concat(entry.constants.values.flat_map do |code: Code| code.values end)
  for name in names_in(entry.part, values)
    return error(bad("the program has no #{name}")) if name.include?("::") and !names.has_key?(name)
  end

  ok()
end

## The spans of the entry for a program, whose files have the numbers in `numbers`. A file that it lacks keeps its
## mark: it is that of a constant that the program does not build.
def spans(entry: Entry, numbers: Map[String, Int]) -> Result[Numbered]
  text = entry.spans
  whole = true
  for at in 0...entry.files.size
    number = numbers.get(entry.files[at], -1)
    if number < 0
      whole = false
      next
    end

    return error(bad("too many files in the program")) if number >= FIRST_NO_CHAR

    text = text.replace(try char(MARK + at), try char(number))
  end

  ok(Numbered(spans: try text.encode("utf-32le"), whole: whole))
end

## The code as a unit of the program. numbered is that of `spans`, and file is the number of its file. An error when
## the program lacks a file that the code has a span in.
def unit(code: Code, numbered: Numbered, file: Int) -> Result[Unit.Unit]
  starts = code.starts
  size = starts[starts.size - 1]
  own = numbered.spans.slice(code.spans * Spans.SPAN_SIZE, size * Spans.SPAN_SIZE)
  if !numbered.whole and (0...size).any? { |index: Int| Spans.at(own, index).file >= MARK }
    return error(bad("a file the program does not have"))
  end

  functions = code.functions.map do |encoded: Function.Encoded| placed(encoded, starts, own) end
  blocks = code.blocks.map do |encoded: Function.Encoded| placed(encoded, starts, own) end
  ok(Unit.of_read(file, functions, blocks, code.values, starts, own, code.shared))
end

private

# The longest line of sizes: three numbers and a digest.
HEAD_LINE = 160

# The mark of the first file of an entry: a character that few lines or columns reach. `write` refuses a module where
# one is equal to a mark in use, or is no character: from 55,296 to 57,343, and above 1,114,111.
MARK = 1_048_576

# The first number that is no character, which no file of a program may have.
FIRST_NO_CHAR = 55_296

# The most files that the spans of an entry are in: each costs a pass over all its spans.
MAX_FILES = 256

# The deepest type of an entry, which is that of the checker (Check.nesting_limit): later stages recurse on a type.
MAX_DEPTH = 1000

# The bytes of an instruction. A hole is in its last four.
INSTRUCTION = 8

# The first piece as JSON.
struct Held
  facts: Facts
  files: List[String]
  code: HeldUnit
  constants: List[HeldUnit]
  signatures: List[Signature]
end

# Lowering.Part without its units.
struct Facts
  key: String
  ids: Int
  functions: List[Lowering.Body]
  constants: List[HeldConstant]
  regexes: List[HeldConstant]
  used: List[String]
  type_names: List[String]
  targets: List[Types.Type]
  constant_targets: List[Types.Type]
  prelude: List[String]
  aliases: Map[String, String]
end

struct HeldConstant
  body: Lowering.Body
  literal: Optional[Ir.Imm]
end

struct HeldUnit
  functions: List[HeldFunction]
  blocks: List[HeldFunction]
  values: List[Function.Value]
  starts: List[Int]
  shared: List[Int]
end

# Function.Encoded, with the size of its code.
struct HeldFunction
  name: String
  params: Int
  captures: Int
  slots: Int
  prelude: Bool
  size: Int
  own: Int
  holes: List[Int]
  refs: List[Int]
end

struct Marked
  spans: Bytes
  files: List[String]
end

# How far a unit was read: how many of its values and runs were met, and the place in the code.
struct Met
  values: Int
  runs: Int
  at: Int
end

def bare(file: String, function: Ir.Function) -> Ir.Unit
  Ir.Unit(function: Ir.Named(function: function, files: [file]), blocks: {})
end

def with_units(constants: List[Lowering.Constant], units: Map[String, Ir.Unit]) -> List[Lowering.Constant]
  constants.map do |constant: Lowering.Constant| constant.with(unit: units.get(constant.body.name)) end
end

def bad(what: String) -> String = "the entry of a module is refused: #{what}"

def head_start(key: String) -> String = "agentica-module #{FORMAT} #{FORMAT_VERSION}\nkey #{key}"

def head(key: String, sizes: List[Int], body: Bytes) -> Bytes
  "#{head_start(key)}\nsizes #{sizes[0]} #{sizes[1]} #{sizes[2]} #{OpenSSL.Digest.sha256_hexdigest(body)}\n".bytes
end

def sizes_of(line: Bytes) -> Result[List[Int]]
  words = line.scrub.split(" ")
  return error(bad("the head")) if words.size != 5

  ok([try words[1].to_i, try words[2].to_i, try words[3].to_i])
end

def char(code: Int) -> Result[String]
  (try Bytes.from_list([code % 256, (code / 256) % 256, code / 65_536, 0])).decode("utf-32le")
end

def all(units: List[Result[HeldUnit]]) -> Result[List[HeldUnit]]
  found: List[HeldUnit] = []
  for unit in units
    found = found.push(try unit)
  end

  ok(found)
end

# The constants that have code, in the order of the part.
def initialized(part: Lowering.Part) -> List[Lowering.Constant]
  part.constants.concat(part.regexes).select do |constant: Lowering.Constant| constant.literal.none? end
end

def facts_of(part: Lowering.Part) -> Facts
  Facts(
    key: part.key,
    ids: part.ids,
    functions: part.functions,
    constants: part.constants.map(&held_constant),
    regexes: part.regexes.map(&held_constant),
    used: part.used,
    type_names: part.type_names,
    targets: part.targets,
    constant_targets: part.constant_targets,
    prelude: part.prelude,
    aliases: part.aliases,
  )
end

def held_constant(constant: Lowering.Constant) -> HeldConstant
  HeldConstant(body: constant.body, literal: constant.literal)
end

def part_of(facts: Facts) -> Lowering.Part
  Lowering.Part(
    key: facts.key,
    ids: facts.ids,
    functions: facts.functions,
    constants: facts.constants.map(&read_constant),
    regexes: facts.regexes.map(&read_constant),
    used: facts.used,
    type_names: facts.type_names,
    targets: facts.targets,
    constant_targets: facts.constant_targets,
    prelude: facts.prelude,
    aliases: facts.aliases,
  )
end

def read_constant(held: HeldConstant) -> Lowering.Constant = Lowering.Constant(body: held.body, literal: held.literal)

def held_unit(unit: Unit.Unit) -> Result[HeldUnit]
  functions = unit.functions.map(&held_function)
  blocks = unit.blocks.map(&held_function)
  if functions.concat(blocks).any? { |held: HeldFunction| held.slots > MAX_U16 }
    return error(bad("too many registers"))
  end

  ok(HeldUnit(functions: functions, blocks: blocks, values: unit.values, starts: unit.starts, shared: unit.far))
end

def held_function(encoded: Function.Encoded) -> HeldFunction
  function = encoded.function
  HeldFunction(
    name: function.name,
    params: function.params,
    captures: function.captures,
    slots: function.slots,
    prelude: encoded.prelude,
    size: encoded.code.length,
    own: encoded.own,
    holes: encoded.holes,
    refs: encoded.refs,
  )
end

# The spans with the marks of their files in place of the numbers, and the files by mark.
def with_marks(spans: Bytes, files: List[String]) -> Result[Marked]
  marks: Map[Bytes, Bytes] = {}
  used: List[String] = []
  out: List[Bytes] = []
  at = 0
  while at < spans.length
    number = spans.slice(at, 4)
    if !marks.has_key?(number)
      mark = used.size
      marks = marks.put(number, try Bytes.from_list([mark % 256, mark / 256, 16, 0]))
      used = used.push(files[number[0] + number[1] * 256 + number[2] * 65_536])
    end

    out = out.push(marks[number]).push(spans.slice(at + 4, 16))
    at += Spans.SPAN_SIZE
  end

  ok(Marked(spans: Bytes.concat(out), files: used))
end

# How many spans the text has: five characters each, a mark of `files` first and no mark or zero after it. The files
# are in the order of their first use.
def span_count(text: String, files: List[String]) -> Result[Int]
  return ok(0) if text == "" and files.empty?
  return error(bad("the files")) if files.empty? or files.size > MAX_FILES or files.uniq.size != files.size
  return error(bad("a span")) if text.include?(try char(0))

  first = try char(MARK)
  same = text
  last = -1
  for at in 0...files.size
    mark = try char(MARK + at)
    place = text.index_of(mark).unwrap_or(-1)
    return error(bad("the files")) if place <= last

    last = place
    same = same.replace(mark, first)
  end

  spans = same.split(first)
  return error(bad("a span")) if spans[0] != ""

  for at in 1...spans.size
    return error(bad("a span")) if spans[at].length != 4
  end

  ok(spans.size - 1)
end

# What the names of the facts and of the code say of each other.
def check_facts(held: Held) -> Result[Void]
  part = part_of(held.facts)
  names = part.functions.map do |body: Lowering.Body| body.name end
  coded = held.code.functions.map do |function: HeldFunction| function.name end
  return error(bad("a function has no code")) if names != coded

  known = Set.new(names)
  if held.signatures.any? { |signature: Signature| !known.include?(signature.name) }
    return error(bad("a signature of no function"))
  end

  wanted = initialized(part).map do |constant: Lowering.Constant| [constant.body.name] end
  built = held.constants.map do |unit: HeldUnit| unit.functions.map do |function: HeldFunction| function.name end end

  return error(bad("a constant has no code")) if wanted != built

  constants = part.constants.concat(part.regexes)
  if constants.map { |constant: Lowering.Constant| constant.body.name }.uniq.size != constants.size
    return error(bad("two constants with one name"))
  end

  return error(bad("a regex constant")) if part.regexes.any? { |constant| !own_id?(constant.body.name, part.ids) }
  return error(bad("a constant")) if constants.any? { |constant: Lowering.Constant| type?(constant.literal) }
  return error(bad("a type")) if deep?(part.targets.concat(part.constant_targets))

  ok()
end

# Whether the name of a regex constant ends in the id of a node of the module.
def own_id?(name: String, ids: Int) -> Bool
  id = name.split("#").last.to_i.unwrap_or(-1)
  id >= 0 and id < ids
end

# An error when a name of the entry, or a text that may be one, is a name of this program only: in another program it
# can be that of something else.
def check_stable(held: Held) -> Result[Void]
  part = part_of(held.facts)
  units = [held.code].concat(held.constants)
  values = units.flat_map do |unit: HeldUnit| unit.values end
  blocks = units.flat_map do |unit: HeldUnit| unit.blocks end
  texts = names_in(part, values)
    .concat(held.files)
    .concat(part.prelude)
    .concat(part.aliases.keys)
    .concat(part.aliases.values)
    .concat(blocks.map do |block: HeldFunction| block.name end)

  for constant in part.constants
    texts = texts.concat(constant.literal.to_a.flat_map(&text_of))
  end

  for value in values
    case value
      Function.Value.Constant(imm) -> texts = texts.concat(text_of(imm))
      _ -> next
    end
  end

  for text in texts
    return error(bad("#{text} is a name of one program")) if Names.of_program?(text)
  end

  ok()
end

def text_of(imm: Ir.Imm) -> List[String]
  case imm
    Ir.Imm.Text(text) -> [text]
    _ -> []
  end
end

# The names in the facts and in the code: functions, constants, types, variants and builtins.
def names_in(part: Lowering.Part, values: List[Function.Value]) -> List[String]
  names = part.used.concat(part.type_names).concat(names_of_types(part.targets.concat(part.constant_targets)))
  constants = part.constants.concat(part.regexes)
  for body in part.functions.concat(constants.map do |constant: Lowering.Constant| constant.body end)
    names = names.push(body.name).concat(body.reads).concat(body.calls)
  end

  for value in values
    case value
      Function.Value.Builtin(name, _) -> names = names.push(name)
      Function.Value.Update(name, _, _) -> names = names.push(name)
      Function.Value.Constant(Ir.Imm.Type(type)) -> names = names.concat(names_of_types([type]))
      Function.Value.Constant(_) -> next
      Function.Value.Number(ref, _) ->
        case ref
          Ref.Ref.Function(name) -> names = names.push(name)
          Ref.Ref.Block -> next
          Ref.Ref.Slot(name) -> names = names.push(name)
          Ref.Ref.Struct(name) -> names = names.push(name)
          Ref.Ref.Variant(name) -> names = names.push(name)
          Ref.Ref.VariantConst(name) -> names = names.push(name)
          Ref.Ref.TypeConst(type) -> names = names.concat(names_of_types([type]))
        end
    end
  end

  names
end

def names_of_types(types: List[Types.Type]) -> List[String]
  names: List[String] = []
  level = types
  while !level.empty?
    names = names.concat(level.map(&Types.name))
    level = level.flat_map(&inner)
  end

  names
end

def type?(literal: Optional[Ir.Imm]) -> Bool
  case literal
    some(Ir.Imm.Type(_)) -> true
    _ -> false
  end
end

# One of the types is deeper than any that the checker takes.
def deep?(types: List[Types.Type]) -> Bool
  level = types
  depth = 0
  while !level.empty?
    return true if depth == MAX_DEPTH

    depth += 1
    level = level.flat_map(&inner)
  end

  false
end

def inner(type: Types.Type) -> List[Types.Type]
  case type
    Types.Type.Struct(_, items) -> items
    Types.Type.Enum(_, items) -> items
    Types.Type.Fn(items, result) -> items.push(result)
    Types.Type.Map(key, value) -> [key, value]
    Types.Type.ATS(key, value) -> [key, value]
    _ ->
      item = Types.item(type)
      return [] if Types.unknown?(item)

      [item]
  end
end

# The units, each with its pieces of the code and its place in the spans, which they use up.
def codes_of(units: List[HeldUnit], code: Bytes, spans: Int) -> Result[List[Code]]
  found: List[Code] = []
  at = 0
  span = 0
  for unit in units
    try check_starts(unit, spans - span)
    widths = try widths_of(unit)
    met = Met(values: 0, runs: 0, at: at)
    functions: List[Function.Encoded] = []
    for held in unit.functions
      met = try checked(held, unit, widths, code, met)
      functions = functions.push(encoded(held, code, met.at))
    end

    blocks: List[Function.Encoded] = []
    for held in unit.blocks
      met = try checked(held, unit, widths, code, met)
      blocks = blocks.push(encoded(held, code, met.at))
    end

    if met.values != widths.size or met.runs != unit.starts.size - 1
      return error(bad("a value or a span that nothing uses"))
    end

    made = Code(
      functions: functions,
      blocks: blocks,
      values: unit.values,
      starts: unit.starts,
      shared: unit.shared,
      spans: span,
    )

    found = found.push(made)
    at = met.at
    span += unit.starts[unit.starts.size - 1]
  end

  return error(bad("the sizes")) if at != code.length or span != spans

  ok(found)
end

# A function with the file and the place that its own run says; `<start>` takes them from that of a constant. The
# offset in the text is not kept.
def placed(encoded: Function.Encoded, starts: List[Int], spans: Bytes) -> Function.Encoded
  found = Spans.at(spans, starts[encoded.own])
  encoded.with(function: encoded.function.with(file: found.file, span: found.span))
end

# Its file and its span are those of `placed`.
def encoded(held: HeldFunction, code: Bytes, stop: Int) -> Function.Encoded
  place = Source.Position(offset: 0, line: 1, column: 1)
  function = Ir.Function(
    name: held.name,
    params: held.params,
    captures: held.captures,
    slots: held.slots,
    body: [],
    file: 0,
    span: Source.Span(start: place, stop: place),
  )

  Function.Encoded(
    function: function,
    code: code.slice(stop - held.size, held.size),
    holes: held.holes,
    refs: held.refs,
    own: held.own,
    prelude: held.prelude,
  )
end

# The starts of the runs go up from 0 to at most `spans`, and the shared runs go up among them.
def check_starts(unit: HeldUnit, spans: Int) -> Result[Void]
  return error(bad("the runs")) if unit.starts.empty? or unit.starts[0] != 0

  last = 0
  for start in unit.starts
    return error(bad("the runs")) if start < last

    last = start
  end

  return error(bad("the runs")) if last > spans

  last = -1
  for run in unit.shared
    return error(bad("the shared runs")) if run <= last

    last = run
  end

  return error(bad("the shared runs")) if last >= unit.starts.size - 1

  ok()
end

# How many bytes the hole of each value has.
def widths_of(unit: HeldUnit) -> Result[List[Int]]
  widths: List[Int] = []
  for value in unit.values
    widths = widths.push(try width(value, unit.blocks.size))
  end

  ok(widths)
end

def width(value: Function.Value, blocks: Int) -> Result[Int]
  case value
    Function.Value.Constant(Ir.Imm.Type(_)) -> error(bad("a constant"))
    Function.Value.Constant(_) -> ok(4)
    Function.Value.Builtin(name, arity) ->
      return error(bad("a builtin")) if name == "" or arity < 0 or arity > MAX_U16

      ok(4)
    Function.Value.Update(name, added, positions) ->
      return error(bad("an update")) if name == "" or added != 0
      return error(bad("an update")) if positions.any? { |position: Int| position < 0 or position > MAX_U16 }

      ok(2)
    Function.Value.Number(ref, added) ->
      case ref
        Ref.Ref.Block ->
          return error(bad("a block")) if added < 0 or added >= blocks

          ok(4)
        Ref.Ref.Function(name) -> named(name, added, 4)
        Ref.Ref.Slot(name) -> named(name, added, 4)
        Ref.Ref.Struct(name) -> named(name, added, 2)
        # A table of `jump-variant` may start before the variant that it names.
        Ref.Ref.Variant(name) ->
          return error(bad("a variant")) if added < -MAX_U16 or added > MAX_U16

          named(name, 0, 2)
        Ref.Ref.VariantConst(name) -> named(name, added, 4)
        Ref.Ref.TypeConst(type) ->
          return error(bad("a type")) if deep?([type])

          named("type", added, 4)
      end
  end
end

def named(name: String, added: Int, width: Int) -> Result[Int]
  return error(bad("a name")) if name == "" or added != 0

  ok(width)
end

# The function fits in the code from met.at on, and its holes and its runs are in the order of their first use, as the
# join takes them.
def checked(held: HeldFunction, unit: HeldUnit, widths: List[Int], code: Bytes, met: Met) -> Result[Met]
  for number in [held.params, held.captures, held.slots]
    return error(bad("a function")) if number < 0 or number > MAX_U16
  end

  size = held.size
  return error(bad("the size of a function")) if held.name == "" or size < 0 or size > code.length - met.at
  return error(bad("the size of a function")) if size != held.refs.size * INSTRUCTION or held.holes.size % 2 != 0

  values = met.values
  holes = held.holes
  free = 0
  hole = 0
  while hole < holes.size
    place = holes[hole]
    value = holes[hole + 1]
    return error(bad("a hole")) if place < free or place > size or value < 0 or value > values or value >= widths.size
    if place % INSTRUCTION < 4 or (place + widths[value] - 1) / INSTRUCTION != place / INSTRUCTION
      return error(bad("a hole"))
    end

    if value == values
      values += 1
    end

    free = place + widths[value]
    hole += 2
  end

  runs = met.runs
  for ref in held.refs
    if ref == runs
      runs += 1
    elsif ref < 0 or ref > runs
      return error(bad("a run"))
    end
  end

  if held.own == runs
    runs += 1
  elsif held.own < 0 or held.own > runs
    return error(bad("a run"))
  end

  return error(bad("a run")) if runs >= unit.starts.size
  return error(bad("the place of a function")) if unit.starts[held.own + 1] - unit.starts[held.own] != 1

  ok(Met(values: values, runs: runs, at: met.at + size))
end
