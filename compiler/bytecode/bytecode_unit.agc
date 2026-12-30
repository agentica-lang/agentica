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

## The code of a module or of a constant.
def of_code(program: Ir.Program, code: Ir.Code, files: Map[String, Int]) -> Result[Unit]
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

  made(shared, functions, blocks)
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

  ok(with_every(try made(shared, encoded, [])))
end

## The unit of an entry (module_entry.agc).
def of_read(
  file: Int,
  functions: List[Function.Encoded],
  blocks: List[Function.Encoded],
  values: List[Function.Value],
  starts: List[Int],
  spans: Bytes,
  far: List[Int],
) -> Unit
  common: Map[Int, String] = {}
  for run in far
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

## The unit when another one may have any of its runs, and not only those with a span of another file.
def with_every(unit: Unit) -> Unit
  size = unit.starts.size - 1
  return unit if unit.common.size == size

  common: Map[Int, String] = {}
  if unit.keys.empty?
    for run in 0...size
      common = common.put(run, Spans.key_of(unit.spans, unit.starts[run], unit.starts[run + 1]))
    end
  else
    for key in unit.keys.keys
      common = common.put(unit.keys[key], key)
    end
  end

  unit.with(common: common)
end

private

def nothing(file: Int) -> Function.Shared = Function.Shared(values: [], index: {}, runs: Spans.no_runs(file))

def made(shared: Function.Shared, functions: List[Function.Encoded], blocks: List[Function.Encoded]) -> Result[Unit]
  runs = shared.runs
  common: Map[Int, String] = {}
  far = Set.new(runs.far)
  if far.size > 0
    for key in runs.index.keys
      id = runs.index[key]
      if far.include?(id)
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
