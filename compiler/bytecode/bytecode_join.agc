## Joins the encoded code of the modules (bytecode_unit.agc) into the function records of a program and the tables that
## they name. An entry of a table is numbered at its first use over all the functions, so the bytes depend only on the
## order of the functions, and not on how they are split in units.

import Ir from "../lower/ir"
import Names from "../lower/lower_names"
import Ref from "../lower/lower_ref"
import Roots from "../lower/lower_roots"
import Types from "../syntax/types"
import Wire from "bytecode_bytes"
import Failure from "bytecode_failure"
import Function from "bytecode_function"
import Pool from "bytecode_pool"
import Spans from "bytecode_spans"
import {MAX_U16} from "bytecode_tables"
import Unit from "bytecode_unit"

## The tables, and the records of the functions so far: the bytes of each, since a list of all their pieces costs more
## for each function the longer it is.
struct Joined
  tables: Function.Tables
  records: List[Bytes]
end

## What the join of one program does not change.
struct Site
  program: Ir.Program
  numbers: Ir.Numbers
end

## The numbers in the program of the first values and runs of a unit, in the order of the unit: the join meets them in
## that order. A value is the bytes that go in its holes.
struct Known
  values: List[Bytes]
  runs: List[Int]
end

## A program with its functions in order, with no body but for `<start>`, and what they name.
struct Described
  program: Ir.Program
  facts: Roots.Facts
end

struct Step
  joined: Joined
  known: Known
end

## The records of `functions` of the unit after those of `before`. blocks is the number of the first block of the unit.
def add(
  site: Site,
  before: Joined,
  unit: Unit.Unit,
  start: Known,
  functions: List[Function.Encoded],
  blocks: Int,
) -> Result[Step]
  tables = before.tables
  records = before.records
  values = start.values
  open = Open(table: tables.spans, runs: start.runs, from: unit.starts[start.runs.size], refs: [], own: 0)

  for encoded in functions
    try Function.check_registers(site.program, encoded)
    open = try numbered(site, open, unit, encoded)
    filled = try filled(site, tables, unit, encoded, values, blocks)
    tables = filled.tables
    values = filled.values
    # The last of the runs is the function's own, which is in its header.
    refs = Bytes.from_list(open.refs).unwrap!.take(encoded.refs.size * 4)
    record = [head(site, encoded, open.own)].concat(filled.code).push(refs)
    records = records.push(Bytes.concat(record))
  end

  ok(
    Step(
      joined: Joined(tables: tables.with(spans: copied(open, unit)), records: records),
      known: Known(values: values, runs: open.runs),
    ),
  )
end

## The units, each with the runs that another one has in `common`. `first` is a key that the table has already. A unit
## with all its runs in `common`, such as each constant of a file, looks for none: only one unit of a file does.
def met(units: List[Unit.Unit], first: String) -> List[Unit.Unit]
  common: Map[String, List[String]] = {}
  for key in units.flat_map { |unit: Unit.Unit| unit.common.values }.push(first).uniq
    file = key.slice(0, key.index_of(",").unwrap_or(0))
    common = common.put(file, common.get(file, []).push(key))
  end

  units.map do |unit: Unit.Unit|
    if unit.common.size == unit.starts.size - 1
      unit
    else
      unit.with(common: shared_with(unit, common.get(unit.file.to_s, [])))
    end
  end
end

## The program, which has units and no functions yet (Ir.Linked), with the functions that the join makes of them.
def described(program: Ir.Program, units: List[Unit.Unit]) -> Result[Described]
  linked = program.linked.unwrap!
  site = Site(program: program, numbers: linked.numbers)
  first = units.map { |unit: Unit.Unit| unit.functions.size }.sum + linked.starts.size
  heads: List[Named] = []
  blocks: List[Named] = []
  for unit in units
    named = try all_named(site, unit, first)
    heads = heads.concat(named.take(unit.functions.size))
    blocks = blocks.concat(named.drop(unit.functions.size))
    first += unit.blocks.size
  end

  # Nothing calls `<start>`: a root has a start of its own.
  starts = linked.starts.map do |start: Ir.Function| Named(function: start, calls: [], reads: [], native: false) end
  table = heads.concat(starts).concat(blocks)
  native = (0...table.size).to_a.select do |index: Int| table[index].native end
  ok(
    Described(
      program: program.with(functions: table.map { |named: Named| named.function }),
      facts: Roots.Facts(
        calls: table.map { |named: Named| named.calls },
        reads: table.map { |named: Named| named.reads },
        native: native,
      ),
    ),
  )
end

## A unit of which nothing is joined yet.
def nothing_known() -> Known = Known(values: [], runs: [])

private

# A function with no body, the numbers of the functions and of the constants that its values name, and whether one is a
# Native builtin.
struct Named
  function: Ir.Function
  calls: List[Int]
  reads: List[Int]
  native: Bool
end

struct Resolved
  tables: Function.Tables
  word: Bytes
end

# The runs of a unit while its functions are joined: the span table, whose bytes lack the last spans it counts, the
# numbers of the runs met, where those spans start in the unit (runs that follow one another are copied at once), and
# the runs of the last function: those of its instructions and its own, as they are in the file, and the number of its
# own.
struct Open
  table: Spans.Table
  runs: List[Int]
  from: Int
  refs: List[Int]
  own: Int
end

# The code of a function in pieces, with the numbers in its holes.
struct Filled
  tables: Function.Tables
  values: List[Bytes]
  code: List[Bytes]
end

# The functions of the unit and then its blocks, of which the first has the number `blocks`.
def all_named(site: Site, unit: Unit.Unit, blocks: Int) -> Result[List[Named]]
  found: List[Named] = []
  for encoded in unit.functions.concat(unit.blocks)
    calls: List[Int] = []
    reads: List[Int] = []
    native = false
    values = (0...(encoded.holes.size / 2)).to_a.map { |hole: Int| encoded.holes[hole * 2 + 1] }
    for value in values.uniq
      case unit.values[value]
        Function.Value.Builtin(name, _) -> native = native or name.start_with?("Native.")
        Function.Value.Number(ref, added) ->
          case ref
            Ref.Ref.Function(_) -> calls = calls.push(try number_of(site, ref, blocks))
            Ref.Ref.Block -> calls = calls.push(blocks + added)
            Ref.Ref.Slot(_) -> reads = reads.push(try number_of(site, ref, blocks))
            _ -> next
          end

        _ -> next
      end
    end

    name = site.numbers.names.get(encoded.function.name, encoded.function.name)
    function = encoded.function.with(name: name, file: unit.file)
    found = found.push(Named(function: function, calls: calls, reads: reads, native: native))
  end

  ok(found)
end

# The runs in `common` of the unit, and those that are in `keys`. A unit that was read has no keys, but the bytes.
def shared_with(unit: Unit.Unit, keys: List[String]) -> Map[Int, String]
  found = unit.common
  return found if keys.empty?

  if unit.keys.empty?
    held: Map[Bytes, Int] = {}
    for run in 0...(unit.starts.size - 1)
      start = unit.starts[run]
      size = unit.starts[run + 1] - start
      held = held.put(unit.spans.slice(start * Spans.SPAN_SIZE, size * Spans.SPAN_SIZE), run)
    end

    for key in keys
      run = held.get(Spans.bytes_of(key), -1)
      if run >= 0
        found = found.put(run, key)
      end
    end

    return found
  end

  for key in keys
    if unit.keys.has_key?(key)
      found = found.put(unit.keys[key], key)
    end
  end

  found
end

# The numbers of the runs of a function, each added to the table when it is new.
def numbered(site: Site, before: Open, unit: Unit.Unit, encoded: Function.Encoded) -> Result[Open]
  open = before
  runs = before.runs
  count = before.table.count
  refs: List[Int] = []
  number = 0
  for ref in encoded.refs.push(encoded.own)
    if ref >= runs.size
      return error(out_of_order(site)) if ref > runs.size

      if unit.common.has_key?(ref)
        open = met_elsewhere(open.with(table: open.table.with(count: count), runs: runs), unit, ref)
        runs = open.runs
        count = open.table.count
      else
        runs = runs.push(count)
        count += unit.starts[ref + 1] - unit.starts[ref]
      end
    end

    number = runs[ref]
    if number < 65_536
      refs = refs.concat([number % 256, number / 256, 0, 0])
    elsif number < 16_777_216
      refs = refs.concat([number % 256, (number / 256) % 256, number / 65_536, 0])
    else
      refs = refs.concat(Wire.u32(number))
    end
  end

  ok(open.with(table: open.table.with(count: count), runs: runs, refs: refs, own: number))
end

# The next run of the unit, which another unit may have given a number.
def met_elsewhere(open: Open, unit: Unit.Unit, ref: Int) -> Open
  table = open.table
  key = unit.common[ref]
  held = table.index.get(key)
  if held.some?
    return open.with(table: copied(open, unit), from: unit.starts[ref + 1], runs: open.runs.push(held.unwrap!))
  end

  number = table.count
  grown = table.with(index: table.index.put(key, number), count: number + unit.starts[ref + 1] - unit.starts[ref])
  open.with(table: grown, runs: open.runs.push(number))
end

# The table with the bytes of the runs met.
def copied(open: Open, unit: Unit.Unit) -> Spans.Table
  size = unit.starts[open.runs.size] - open.from
  return open.table if size == 0

  spans = unit.spans.slice(open.from * Spans.SPAN_SIZE, size * Spans.SPAN_SIZE)
  open.table.with(chunks: Wire.add_all(open.table.chunks, Wire.of_bytes([spans])))
end

def filled(
  site: Site,
  before: Function.Tables,
  unit: Unit.Unit,
  encoded: Function.Encoded,
  known: List[Bytes],
  blocks: Int,
) -> Result[Filled]
  tables = before
  values = known
  holes = encoded.holes
  code: List[Bytes] = []
  at = 0
  hole = 0
  while hole < holes.size
    value = holes[hole + 1]
    if value >= values.size
      return error(out_of_order(site)) if value > values.size

      found = try resolved(site, tables, unit.values[value], blocks)
      tables = found.tables
      values = values.push(found.word)
    end

    word = values[value]
    code = code.push(encoded.code.slice(at, holes[hole] - at)).push(word)
    at = holes[hole] + word.size
    hole += 2
  end

  ok(Filled(tables: tables, values: values, code: code.push(encoded.code.drop(at))))
end

# A unit numbers its values and its runs in the order of their first use, and so it is joined.
def out_of_order(site: Site) -> String
  Failure.internal(site.program, "the values of a unit are not in the order of their use")
end

# The record up to its code: the name, the counts, the run of the function, whether it is of the prelude (the VM
# reports an error in it at the user's call) and the number of instructions.
def head(site: Site, encoded: Function.Encoded, own: Int) -> Bytes
  function = encoded.function
  flag = 0
  if encoded.prelude
    flag = 1
  end

  bytes = Wire.string(site.numbers.names.get(function.name, function.name))
  for number in [function.params, function.captures, function.slots, own, flag, encoded.refs.size]
    bytes = bytes.concat(Wire.u32(number))
  end

  Bytes.from_list(bytes).unwrap!
end

# The bytes that go in the holes of the value, and the tables with its entry.
def resolved(site: Site, tables: Function.Tables, value: Function.Value, blocks: Int) -> Result[Resolved]
  case value
    Function.Value.Constant(imm) -> ok(constant(tables, imm))
    Function.Value.Builtin(name, arity) ->
      bytes = Wire.string(name).concat(Wire.u32(arity))
      found = Pool.intern(tables.builtins, "#{arity}:#{name}", bytes)
      ok(Resolved(tables: tables.with(builtins: found.pool), word: wide(found.id)))
    Function.Value.Update(name, added, positions) ->
      base = 0
      if name != ""
        base = try number_of(site, Ref.Ref.Struct(name), blocks)
      end

      update(site, tables, base + added, positions)
    Function.Value.Number(ref, added) ->
      case ref
        Ref.Ref.TypeConst(type) ->
          ok(constant(tables, Ir.Imm.Text(Types.json_name(Names.renamed(type, site.numbers.names)))))
        Ref.Ref.VariantConst(_) -> ok(constant(tables, Ir.Imm.Int(try number_of(site, ref, blocks))))
        Ref.Ref.Struct(_) -> narrow(site, tables, try number_of(site, ref, blocks) + added)
        Ref.Ref.Variant(_) -> narrow(site, tables, try number_of(site, ref, blocks) + added)
        _ -> ok(Resolved(tables: tables, word: wide(try number_of(site, ref, blocks) + added)))
      end
  end
end

def constant(tables: Function.Tables, imm: Ir.Imm) -> Resolved
  found = Function.intern_constant(tables.constants, imm)
  Resolved(tables: tables.with(constants: found.pool), word: wide(found.id))
end

# The number of an update, the struct and the positions it sets. The VM reads it as a u16, so the table holds at most
# 65,535 updates.
def update(site: Site, tables: Function.Tables, number: Int, positions: List[Int]) -> Result[Resolved]
  key = "#{number}:#{positions}"
  found = Pool.find(tables.updates, key)
  return narrow(site, tables, found.unwrap!) if found.some?

  updates = tables.updates
  return error(Failure.limit(site.program, 0, "struct updates", site.program.span)) if updates.count >= MAX_U16

  entry = Wire.u32(number).concat(Wire.u32(positions.size))
  for position in positions
    entry = entry.concat(Wire.u32(position))
  end

  narrow(site, tables.with(updates: Pool.add(updates, key, entry)), updates.count)
end

def number_of(site: Site, ref: Ref.Ref, blocks: Int) -> Result[Int]
  found = Ref.number(ref, blocks, site.numbers)
  return error(Failure.internal(site.program, "the program has no #{ref.inspect}")) if found.none?

  ok(found.unwrap!)
end

def wide(number: Int) -> Bytes = Bytes.from_list(Wire.u32(number)).unwrap!

def narrow(site: Site, tables: Function.Tables, number: Int) -> Result[Resolved]
  if number < 0 or number > MAX_U16
    return error(Failure.internal(site.program, "a number of a table does not fit in 16 bits"))
  end

  ok(Resolved(tables: tables, word: Bytes.from_list(Wire.u16(number)).unwrap!))
end
