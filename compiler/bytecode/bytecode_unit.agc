## The code of one module, encoded alone: the functions with holes in place of the numbers of the program, and the
## values and spans they share.

import Ir from "../lower/ir"
import Wire from "bytecode_bytes"
import Function from "bytecode_function"
import Spans from "bytecode_spans"

## Encoded code. file is the number of its file. keys has the number of each run of spans by its key (Spans.Runs), and
## common the key of those that another unit may have too. starts, spans and far are those of Spans.Runs. A unit that
## was read (of_read) has no keys.
struct Unit
  file: Int
  functions: List[Function.Encoded]
  blocks: List[Function.Encoded]
  values: List[Function.Value]
  starts: List[Int]
  spans: Bytes
  keys: Map[String, Int]
  common: Map[Int, String]
  far: List[Int]
end

## The code of a module or of a constant. every says that another unit may have any of its runs, and not only those
## with a span of another file.
def of_code(program: Ir.Program, code: Ir.Code, files: Map[String, Int], every: Bool) -> Result[Unit]
  shared = nothing(files[code.file])
  functions: List[Function.Encoded] = []
  base = 0
  for unit in code.units
    numbers = unit.function.files.map do |file: String| files[file] end
    coded = try Function.encode(program, shared, unit.function.function, numbers, base)
    shared = coded.shared
    functions = functions.push(coded.encoded)
    base += unit.blocks.size
  end

  blocks: List[Function.Encoded] = []
  base = 0
  for unit in code.units
    for at in 0...unit.blocks.size
      named = unit.blocks[at]
      numbers = named.files.map do |file: String| files[file] end
      coded = try Function.encode(program, shared, named.function, numbers, base)
      shared = coded.shared
      blocks = blocks.push(coded.encoded)
    end

    base += unit.blocks.size
  end

  made(shared, functions, blocks, every)
end

## Functions that hold numbers already.
def of_numbered(program: Ir.Program, functions: List[Ir.Function]) -> Result[Unit]
  files = (0...program.sources.size).to_a
  shared = nothing(0)
  encoded: List[Function.Encoded] = []
  for function in functions
    coded = try Function.encode(program, shared, function, files, 0)
    shared = coded.shared
    encoded = encoded.push(coded.encoded)
  end

  made(shared, encoded, [], true)
end

## The unit of an entry (module_entry.agc). far has the runs that go in `common` unless `every` puts all of them there.
def of_read(
  file: Int,
  functions: List[Function.Encoded],
  blocks: List[Function.Encoded],
  values: List[Function.Value],
  starts: List[Int],
  spans: Bytes,
  far: List[Int],
  every: Bool,
) -> Unit
  common: Map[Int, String] = {}
  runs = far
  if every
    runs = (0...(starts.size - 1)).to_a
  end

  for run in runs
    common = common.put(run, Spans.key_of(spans, starts[run], starts[run + 1]))
  end

  Unit(
    file: file,
    functions: functions,
    blocks: blocks,
    values: values,
    starts: starts,
    spans: spans,
    keys: {},
    common: common,
    far: far,
  )
end

## The unit of a constant, whose function has another name in the program.
def named(unit: Unit, name: String) -> Unit
  first = unit.functions[0]
  unit.with(functions: [first.with(function: first.function.with(name: name))])
end

private

def nothing(file: Int) -> Function.Shared = Function.Shared(values: [], index: {}, runs: Spans.no_runs(file))

def made(
  shared: Function.Shared,
  functions: List[Function.Encoded],
  blocks: List[Function.Encoded],
  every: Bool,
) -> Result[Unit]
  runs = shared.runs
  common: Map[Int, String] = {}
  far = Set.new(runs.far)
  if every or far.size > 0
    for key in runs.index.keys
      id = runs.index[key]
      if every or far.include?(id)
        common = common.put(id, key)
      end
    end
  end

  ok(
    Unit(
      file: runs.file,
      functions: functions,
      blocks: blocks,
      values: shared.values,
      starts: runs.starts,
      spans: try Wire.join(runs.chunks),
      keys: runs.index,
      common: common,
      far: runs.far,
    ),
  )
end
