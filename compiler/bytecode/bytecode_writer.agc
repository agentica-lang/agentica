## The bytecode writer: the .agcb bytes of a lowered program.
## The file is, in this order, the header, the sources, the spans, the constants, the structs, the JSON field types,
## the Decodable structs, the enums, the struct updates, the Globals count, the builtins, the functions, the entry and,
## when some enum can be decoded, the Decodable enums, the Struct instances and the Field defaults
## (docs/vm/03-ir-and-bytecode.md 4.6).
## tests/test_frontend_bytecode.py compares them with frozen goldens.
##
## The functions are walked first, because they decide the entries of the constant, update, builtin and span tables,
## which come before them in the file. The output is a list of chunks that is joined once at the end.
##
## Recursion: only the JSON field types recurse (bytecode_types.agc, 1 VM frame for each level, at most 1,024 levels).

import Problems from "../diagnostics/problem"
import Ir from "../lower/ir"
import Types from "../syntax/types"
import Wire from "bytecode_bytes"
import Failure from "bytecode_failure"
import Function from "bytecode_function"
import Join from "bytecode_join"
import Pool from "bytecode_pool"
import Spans from "bytecode_spans"
import {FORMAT_VERSION, MAX_U16} from "bytecode_tables"
import JsonTypes from "bytecode_types"
import Unit from "bytecode_unit"

## The result of writing: the bytes of the file, or the first problem (BYTECODE-LIMIT or BYTECODE-INTERNAL).
enum Written
  Done(Bytes)
  Failed(Problems.Problem)
end

## What `write_over` gives: the bytes or the first problem, and the tables after the program (the seed when it failed).
struct Over
  written: Written
  tables: Function.Tables
end

## What the files of the roots of one program share (Ir.Program.roots): the tables, with each function written once.
## The spans leave out the first one, which is the root's.
struct Shared
  program: Ir.Program
  version: String
  sections: Sections
  spans: Bytes
end

enum Sharing
  Done(Shared)
  Failed(Problems.Problem)
end

## Writes the program. version is the Agentica version that the header names; the VM loads the file only when it is
## its own, so an empty one is BYTECODE-INTERNAL.
def write(program: Ir.Program, version: String) -> Written = write_over(program, version, no_tables()).written

## Writes the program with the units of its codes (Ir.Linked.codes, in order), which are then not encoded. Units that
## are not of the files and the functions of the codes, or that name what the program lacks, are BYTECODE-INTERNAL.
## When some were read from entries, that says that an entry is wrong, and the caller compiles again without them.
def write_units(program: Ir.Program, version: String, units: List[Unit.Unit]) -> Written
  if !paired?(program.linked.unwrap_or(Ir.Linked(codes: [], starts: [], numbers: Ir.no_numbers())), units)
    return Written.Failed(Problems.unpack(Failure.internal(program, "the units are not those of the program")))
  end

  over(program, version, no_tables(), units).written
end

## The tables of a program that has none yet.
def no_tables() -> Function.Tables
  empty = Wire.no_prefix()
  Function.Tables(
    constants: Pool.empty(),
    updates: Pool.empty(),
    builtins: Pool.empty(),
    spans: Spans.Table(index: {}, chunks: Wire.start(), count: 0),
    types: Pool.empty(),
    written: Function.Written(
      functions: empty,
      structs: empty,
      enums: empty,
      decodable: empty,
      decodable_enums: empty,
      instances: empty,
      defaults: empty,
      struct_index: {},
      enum_index: {},
      texts: [],
    ),
  )
end

## Writes the program over `seed`, the tables of an earlier program whose functions and types this one starts with:
## each entry of those tables keeps its number, as a session of `std/code` needs (compiler/session/). The file
## has only the entries after the seed's, and of each source of the seed only the text it gained since, which the
## session's child loads over that program (vm/loader.c, a session load). Over no tables, it is the whole file.
def write_over(program: Ir.Program, version: String, seed: Function.Tables) -> Over = over(program, version, seed, [])

## Writes what the roots of the program share, with the units of its codes; `root_file` then gives the file of each.
def write_shared(program: Ir.Program, version: String, units: List[Unit.Unit]) -> Sharing
  result = shared(program, version, units)
  return Sharing.Done(result.unwrap!) if result.ok?

  Sharing.Failed(Problems.unpack(result.message))
end

## The bytes of the file of the root at `at` of Program.roots. A function that the root does not have is written as
## its `other`, and a source it does not have with a name in std/, so that a coverage run does not list it.
def root_file(shared: Shared, at: Int) -> Written
  root = shared.program.roots[at]
  pieces = shared.sections.pieces
  count = shared.program.functions.size
  # The start and the stub of each root come after the functions, in that order.
  other = pieces[count + at * 2 + 1]
  functions: List[Bytes] = []
  for index in 0...count
    if index == shared.program.entry and shared.program.globals > 0
      functions = functions.push(pieces[count + at * 2])
    elsif root.functions.include?(index)
      functions = functions.push(named(pieces[index], shared.program.functions[index].name, root.names.get(index)))
    else
      functions = functions.push(other)
    end
  end

  sources: List[Ir.SourceFile] = []
  for source in shared.program.sources
    if root.sources.include?(sources.size)
      sources = sources.push(source)
    else
      sources = sources.push(source.with(name: "std/#{source.name}"))
    end
  end

  program = shared.program.with(sources: sources, written: root.written, entry: root.entry, globals: root.globals)

  tables = shared.sections.tables
  own = tables.written.with(
    functions: tables.written.functions.with(chunks: Wire.of_bytes(functions)),
    structs: struct_records(program, Wire.no_prefix()),
    enums: enum_records(program, Wire.no_prefix()),
  )

  first = Wire.add(Wire.start(), Spans.span_bytes(root.file, root.span))
  spans = tables.spans.with(chunks: Wire.add_all(first, Wire.of_bytes([shared.spans])))
  sections = shared.sections.with(tables: tables.with(spans: spans, written: own))
  result = assemble(program, shared.version, no_tables(), sections)
  return Written.Done(result.unwrap!) if result.ok?

  Written.Failed(Problems.unpack(result.message))
end

private

# The tables of a program and the sections of its JSON types. pieces are the functions one by one, and after them the
# `start` and the `other` of each root, for a program with roots (Ir.Program.roots); the tables then have no function.
struct Sections
  tables: Function.Tables
  json: JsonTypes.Section
  pieces: List[Bytes]
end

# The bytes of a program and the tables after it.
struct Built
  bytes: Bytes
  tables: Function.Tables
end

# The functions of a program after the first `from`, with their Type constants as the Ints of their entries in the
# type table, and that table.
struct Typed
  functions: List[Ir.Function]
  types: Pool.Pool
end

# The records of the Field defaults section and the constant table with their constants.
struct Defaults
  records: Wire.Prefix
  constants: Pool.Pool
end

# A struct or an enum of a field type is found by its name, or by `#N` for the entry at N, which a session of
# `std/code` writes where a name may stand for several entries (compiler/session/session_image.agc).
# Each Type constant (Ir.Imm.Type) as the Int of the entry of its type in the type table, in the functions after the
# first `from`.
def typed_constants(
  program: Ir.Program,
  struct_index: Map[String, Int],
  enum_index: Map[String, Int],
  types: Pool.Pool,
  from: Int,
) -> Result[Typed]
  fresh = program.functions.drop(from)
  return ok(Typed(functions: fresh, types: types)) if !fresh.any?(&typed?)

  pool = types
  functions: List[Ir.Function] = []
  for function in fresh
    body: List[Ir.Instr] = []
    for instr in function.body
      out = instr
      case instr.imm
        Ir.Imm.Type(type) ->
          found = try JsonTypes.target(program, struct_index, enum_index, pool, type)
          pool = found.pool
          out = instr.with(imm: Ir.Imm.Int(found.id))
        _ -> out = instr
      end

      body = body.push(out)
    end

    functions = functions.push(function.with(body: body))
  end

  return error(Failure.limit(program, 0, "JSON field types", program.span)) if pool.count > MAX_U16

  ok(Typed(functions: functions, types: pool))
end

def typed?(function: Ir.Function) -> Bool
  function.body.any? do |instr: Ir.Instr|
    case instr.imm
      Ir.Imm.Type(_) -> true
      _ -> false
    end
  end
end

# Each unit is of the file of its code, and has its functions.
def paired?(linked: Ir.Linked, units: List[Unit.Unit]) -> Bool
  return false if units.size != linked.codes.size

  for at in 0...units.size
    code = linked.codes[at]
    return false if units[at].file != linked.numbers.files[code.file]

    names = code.units.map do |unit: Ir.Unit| unit.function.function.name end
    return false if units[at].functions.map { |encoded: Function.Encoded| encoded.function.name } != names
  end

  true
end

def over(program: Ir.Program, version: String, seed: Function.Tables, units: List[Unit.Unit]) -> Over
  if version == ""
    return Over(
      written: Written.Failed(Problems.unpack(Failure.internal(program, "the Agentica version is empty"))),
      tables: seed,
    )
  end

  result = build(program, version, seed, units)
  return Over(written: Written.Done(result.unwrap!.bytes), tables: result.unwrap!.tables) if result.ok?

  Over(written: Written.Failed(Problems.unpack(result.message)), tables: seed)
end

def build(program: Ir.Program, version: String, seed: Function.Tables, units: List[Unit.Unit]) -> Result[Built]
  sections = try encoded(program, seed, units)
  bytes = try assemble(program, version, seed, sections)
  ok(Built(bytes: bytes, tables: sections.tables))
end

# Everything `root_file` needs that does not depend on the root.
def shared(program: Ir.Program, version: String, units: List[Unit.Unit]) -> Result[Shared]
  sections = try encoded(program, no_tables(), units)
  spans = try Wire.join(sections.tables.spans.chunks)
  ok(Shared(program: program, version: version, sections: sections, spans: spans.drop(Spans.SPAN_SIZE)))
end

# The tables with every function of the program in them, and the sections of its JSON types.
def encoded(program: Ir.Program, seed: Function.Tables, units: List[Unit.Unit]) -> Result[Sections]
  held = seed.written
  start = unwritten(seed)
  try check_limits(program, held.structs.count)
  struct_index = held.struct_index
  at = held.structs.count
  for entry in program.structs.drop(at)
    struct_index = struct_index.put(entry.name, at).put("##{at}", at)
    at += 1
  end

  enum_index = held.enum_index
  at = held.enums.count
  for entry in program.enums.drop(at)
    enum_index = enum_index.put(entry.name, at).put("##{at}", at)
    at += 1
  end

  sections = JsonTypes.Section(
    types: start.types,
    decodable: start.written.decodable,
    enums: start.written.decodable_enums,
    instances: start.written.instances,
  )

  built = try JsonTypes.build(program, struct_index, enum_index, start.types, sections)
  typed = Typed(functions: [], types: built.types)
  if program.linked.none?
    typed = try typed_constants(program, struct_index, enum_index, built.types, held.functions.count)
  end

  json = built.with(types: typed.types)
  # The span of the program is the first run of the span table.
  first = Spans.span_key(0, program.span)
  spans = start.spans
  if !spans.index.has_key?(first)
    spans = Spans.Table(
      index: spans.index.put(first, spans.count),
      chunks: Wire.add(spans.chunks, Spans.span_bytes(0, program.span)),
      count: spans.count + 1,
    )
  end

  joined = try joined_functions(program, typed.functions, units, start.with(spans: spans, types: json.types), first)
  tables = joined.tables
  # Each root adds two records of its own.
  count = held.functions.count + joined.records.size - 2 * program.roots.size
  functions = Wire.start()
  pieces: List[Bytes] = []
  if program.roots.size == 0
    functions = Wire.of_bytes(joined.records)
  else
    pieces = joined.records
  end

  found = field_defaults(program, tables.constants, start.written.defaults)
  written = Function.Written(
    functions: Wire.Prefix(count: count, records: count, chunks: functions),
    structs: struct_records(program, start.written.structs),
    enums: enum_records(program, start.written.enums),
    decodable: json.decodable,
    decodable_enums: json.enums,
    instances: json.instances,
    defaults: found.records,
    struct_index: struct_index,
    enum_index: enum_index,
    texts: program.sources.map { |source: Ir.SourceFile| source.text },
  )

  tables = tables.with(constants: found.constants, written: written)
  ok(Sections(tables: tables, json: json, pieces: pieces))
end

def unit_of(
  program: Ir.Program,
  code: Ir.Code,
  files: Map[String, Int],
  made: List[Unit.Unit],
  at: Int,
) -> Result[Unit.Unit]
  return Unit.of_code(program, code, files) if made.empty?

  ok(made[at])
end

# The records of the functions, and those of the `start` and the `other` of each root after them. A program that is
# joined already (Ir.Program.linked), such as that of a session, is one unit: its functions `fresh`. `first` is the key
# of the first run. made are the units of its codes, or nothing when they are to be encoded.
def joined_functions(
  program: Ir.Program,
  fresh: List[Ir.Function],
  made: List[Unit.Unit],
  tables: Function.Tables,
  first: String,
) -> Result[Join.Joined]
  linked = program.linked.unwrap_or(Ir.Linked(codes: [], starts: fresh, numbers: Ir.no_numbers()))
  extra = program.roots.flat_map do |root: Ir.Root| [root.start.unwrap_or(root.other), root.other] end
  units: List[Unit.Unit] = [try Unit.of_numbered(program, linked.starts), try Unit.of_numbered(program, extra)]
  base = linked.starts.size
  seen: Set[String] = Set.new([])
  for at in 0...linked.codes.size
    code = linked.codes[at]
    unit = try unit_of(program, code, linked.numbers.files, made, at)
    if code.constant or seen.include?(code.file)
      unit = Unit.with_every(unit)
    end

    seen = seen.add(code.file)
    units = units.push(unit)
    base += unit.functions.size
  end

  units = Join.met(units, first)
  starts = units[0]
  others = units[1]
  units = units.drop(2)
  site = Join.Site(program: program, numbers: linked.numbers)
  joined = Join.Joined(tables: tables, records: [])
  known: List[Join.Known] = []
  bases: List[Int] = []
  for unit in units
    step = try Join.add(site, joined, unit, Join.nothing_known(), unit.functions, base)
    joined = step.joined
    known = known.push(step.known)
    bases = bases.push(base)
    base += unit.blocks.size
  end

  joined = (try Join.add(site, joined, starts, Join.nothing_known(), starts.functions, 0)).joined
  for at in 0...units.size
    joined = (try Join.add(site, joined, units[at], known[at], units[at].blocks, bases[at])).joined
  end

  ok((try Join.add(site, joined, others, Join.nothing_known(), others.functions, 0)).joined)
end

# The file: its sections in order, each with what the tables have after the seed.
def assemble(program: Ir.Program, version: String, seed: Function.Tables, sections: Sections) -> Result[Bytes]
  held = seed.written
  tables = sections.tables
  json = sections.json
  written = tables.written
  head = try sources(header(version), program, held.texts)
  out = head
    |> Wire.add(Wire.u32(tables.spans.count - seed.spans.count))
    |> Wire.add_all(tables.spans.chunks)
    |> pool_section(tables.constants, seed.constants)
    |> records(written.structs, held.structs)
    |> pool_section(json.types, seed.types)
    |> records(json.decodable, held.decodable)
    |> records(written.enums, held.enums)
    |> pool_section(tables.updates, seed.updates)
    |> Wire.add(Wire.u32(program.globals))
    |> pool_section(tables.builtins, seed.builtins)
    |> records(written.functions, held.functions)
    |> Wire.add(Wire.u32(program.entry))
    |> decodable_enums(json, held, written.defaults.records > held.defaults.records)
    |> field_default_section(written.defaults, held.defaults)

  joined = Wire.join(out)
  return error(Failure.internal(program, joined.message)) if !joined.ok?

  ok(joined.unwrap!)
end

# The record of the function `name` with the name `own` in its place, when it has one: the name comes first.
def named(piece: Bytes, name: String, own: Optional[String]) -> Bytes
  return piece if own.none?

  first = Wire.string(name).size
  Bytes.concat([Bytes.from_list(Wire.string(own.unwrap!)).unwrap!, piece.drop(first)])
end

# The seed with no bytes in its tables, which then hold only what is written after it.
def unwritten(seed: Function.Tables) -> Function.Tables
  held = seed.written
  seed.with(
    constants: blank(seed.constants),
    updates: blank(seed.updates),
    builtins: blank(seed.builtins),
    spans: seed.spans.with(chunks: Wire.start()),
    types: blank(seed.types),
    written: held.with(
      functions: blank_records(held.functions),
      structs: blank_records(held.structs),
      enums: blank_records(held.enums),
      decodable: blank_records(held.decodable),
      decodable_enums: blank_records(held.decodable_enums),
      instances: blank_records(held.instances),
      defaults: blank_records(held.defaults),
    ),
  )
end

def blank(pool: Pool.Pool) -> Pool.Pool = pool.with(chunks: Wire.start())

def blank_records(prefix: Wire.Prefix) -> Wire.Prefix = prefix.with(chunks: Wire.start())

# The decodable enums, after the entry: a count and the records, then the struct instances the same way. Each is
# written only when there is a new one or a later section follows, so a program without one has the bytes it always
# had; a section is empty (a count of 0) only before the next one.
def decodable_enums(out: Wire.Chunks, json: JsonTypes.Section, held: Function.Written, more: Bool) -> Wire.Chunks
  instances = json.instances.records > held.instances.records or more
  return out if json.enums.records == held.decodable_enums.records and !instances

  enums = records(out, json.enums, held.decodable_enums)
  return enums if !instances

  records(enums, json.instances, held.instances)
end

# A section of records: the number of those after `held`, then their bytes.
def records(out: Wire.Chunks, prefix: Wire.Prefix, held: Wire.Prefix) -> Wire.Chunks
  Wire.add_all(Wire.add(out, Wire.u32(prefix.records - held.records)), prefix.chunks)
end

# The Field defaults section, written only when it has a new record.
def field_default_section(out: Wire.Chunks, prefix: Wire.Prefix, held: Wire.Prefix) -> Wire.Chunks
  return out if prefix.records == held.records

  records(out, prefix, held)
end

# The Field defaults section, last in the file: a count, then for each field with a default, in struct and field
# order, the struct, the field, a kind (1 constant, 2 empty List, 3 empty Map, 4 variant) and its number (the constant
# or the variant; 0 otherwise). The constants join the table.
def field_defaults(program: Ir.Program, constants: Pool.Pool, held: Wire.Prefix) -> Defaults
  entries = held.chunks
  count = held.records
  pool = constants
  index = held.count
  for entry in program.structs.drop(held.count)
    field = 0
    for default in entry.defaults
      kind = 0
      number = 0
      case default
        Ir.FieldDefault.Required -> kind = 0
        Ir.FieldDefault.Value(imm) ->
          interned = Function.intern_constant(pool, imm)
          pool = interned.pool
          kind = 1
          number = interned.id
        Ir.FieldDefault.EmptyList -> kind = 2
        Ir.FieldDefault.EmptyMap -> kind = 3
        Ir.FieldDefault.Variant(id) ->
          kind = 4
          number = id
      end

      if kind > 0
        record = Wire.u32(index).concat(Wire.u32(field)).concat(Wire.u32(kind)).concat(Wire.u32(number))
        entries = Wire.add(entries, record)
        count += 1
      end

      field += 1
    end

    index += 1
  end

  Defaults(records: Wire.Prefix(count: program.structs.size, records: count, chunks: entries), constants: pool)
end

# The first limits of the format, in this order. The limits of the types, the registers and the updates are met
# while those are written. The first `held` structs were checked when they were written.
def check_limits(program: Ir.Program, held: Int) -> Result[Void]
  span = program.span
  return error(Failure.limit(program, 0, "structs", span)) if program.structs.size > MAX_U16

  variants = 0
  for entry in program.enums
    variants += entry.variants.size
  end

  return error(Failure.limit(program, 0, "enum variants", span)) if variants > MAX_U16

  for entry in program.structs.drop(held)
    return error(Failure.limit(program, 0, "fields in one struct", span)) if entry.fields.size > MAX_U16
  end

  for entry in program.enums
    for variant in entry.variants
      return error(Failure.limit(program, 0, "payload items in one variant", span)) if variant.size > MAX_U16
    end
  end

  return error(Failure.limit(program, 0, "module constants", span)) if program.globals > MAX_U16

  ok()
end

# The magic, the format version and the Agentica version.
def header(version: String) -> Wire.Chunks
  out = Wire.add(Wire.start(), [65, 71, 67, 66])
  out = Wire.add(out, Wire.u32(FORMAT_VERSION))
  Wire.add_text(out, version)
end

# A table of entries: the number of those after the seed's, then their bytes.
def pool_section(out: Wire.Chunks, pool: Pool.Pool, seed: Pool.Pool) -> Wire.Chunks
  Wire.add_all(Wire.add(out, Wire.u32(pool.count - seed.count)), pool.chunks)
end

# The sources: the stored name of each file and its text. A source of the seed, whose text as written then is in
# `held`, has only the text it gained since: a session's text only grows.
def sources(out: Wire.Chunks, program: Ir.Program, held: List[String]) -> Result[Wire.Chunks]
  chunks = Wire.add(out, Wire.u32(program.sources.size))
  at = 0
  for source in program.sources
    text = source.text
    if at < held.size
      before = held[at]
      if !text.start_with?(before)
        return error(Failure.internal(program, "the text of a source of the session changed"))
      end

      text = text.slice(before.length, text.length - before.length)
    end

    chunks = Wire.add_text(Wire.add_text(chunks, source.name), text)
    at += 1
  end

  ok(chunks)
end

# The name of a struct or an enum as the program writes it: display_name, with the import alias of its std/ module.
def written_name(program: Ir.Program, name: String) -> String
  bare = Types.display_name(name)
  alias = program.written.get(name.slice(0, name.length - bare.length), "")
  return bare if alias == ""

  "#{alias}.#{bare}"
end

# The records of the structs, after those of `held`: the name as the user wrote it, and the fields.
def struct_records(program: Ir.Program, held: Wire.Prefix) -> Wire.Prefix
  chunks = held.chunks
  for entry in program.structs.drop(held.count)
    chunks = Wire.add_text(chunks, written_name(program, entry.name))
    chunks = Wire.add(chunks, Wire.u32(entry.fields.size))
    for field in entry.fields
      chunks = Wire.add_text(chunks, field)
    end
  end

  Wire.Prefix(count: program.structs.size, records: program.structs.size, chunks: chunks)
end

# The records of the enums, after those of `held`: the name as the user wrote it, and the variants with their payload
# sizes.
def enum_records(program: Ir.Program, held: Wire.Prefix) -> Wire.Prefix
  chunks = held.chunks
  for entry in program.enums.drop(held.count)
    chunks = Wire.add_text(chunks, written_name(program, entry.name))
    chunks = Wire.add(chunks, Wire.u32(entry.variants.size))
    for variant in entry.variants
      chunks = Wire.add_text(chunks, variant.name)
      chunks = Wire.add(chunks, Wire.u32(variant.size))
    end
  end

  Wire.Prefix(count: program.enums.size, records: program.enums.size, chunks: chunks)
end
