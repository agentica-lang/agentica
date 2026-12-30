## The span table of the .agcb: runs of spans, one run for the spans of each instruction and each function. Two runs
## with the same spans are one entry, so an instruction names its run by the number of the first span, and a run may be
## empty. A span is written as the index of its source and the line and column of its start and end.

import Ir from "../lower/ir"
import Source from "../syntax/source"
import Wire from "bytecode_bytes"

## The bytes of a span in the file.
SPAN_SIZE = 20

## The runs of one unit: the number of each by its key, where each starts in the spans of the unit (one more at the
## end), and their bytes. file is the number in the program of the file of the unit, and far has the runs with a span
## of another file, and the empty run.
struct Runs
  file: Int
  index: Map[String, Int]
  starts: List[Int]
  chunks: Wire.Chunks
  far: List[Int]
end

## A span and the number in the program of its file.
struct Place
  file: Int
  span: Source.Span
end

## The span table of a program: the number of each run that another unit or a later program may have too, by its key,
## the bytes of the spans, and how many there are.
struct Table
  index: Map[String, Int]
  chunks: Wire.Chunks
  count: Int
end

struct Interned
  runs: Runs
  id: Int
end

def no_runs(file: Int) -> Runs = Runs(file: file, index: {}, starts: [0], chunks: Wire.start(), far: [])

## The run of the spans of the written instruction that starts at body[at] and stands for `count` instructions (more
## than one for a run of `step`): the runs with it added when it is new, and its number. files has the number in the
## program of each file that Instr.file counts, the unit's own first. Nearly every instruction has one span, which
## skips the lists the general case builds.
def intern_run(runs: Runs, body: List[Ir.Instr], at: Int, count: Int, files: List[Int]) -> Interned
  # With one instruction and one span the general path below has keys = [span_key(file, span)], so its key is that one
  # key (join of one item) and run_bytes is span_bytes(file, span): intern_one builds exactly the same key and bytes.
  first = body[at]
  return intern_one(runs, first.file, first.spans[0], files) if count == 1 and first.spans.size == 1

  keys: List[String] = []
  far = false
  for offset in 0...count
    instr = body[at + offset]
    far = far or files[instr.file] != runs.file
    for span in instr.spans
      keys = keys.push(span_key(files[instr.file], span))
    end
  end

  key = keys.join(";")
  found = runs.index.get(key)
  return Interned(runs: runs, id: found.unwrap!) if found.some?

  added(runs, key, run_bytes(body, at, count, files), keys.size, far or keys.empty?)
end

## The run of one span in the file at `file` of `files`.
def intern_one(runs: Runs, file: Int, span: Source.Span, files: List[Int]) -> Interned
  number = files[file]
  key = span_key(number, span)
  found = runs.index.get(key)
  return Interned(runs: runs, id: found.unwrap!) if found.some?

  added(runs, key, span_bytes(number, span), 1, number != runs.file)
end

## The five numbers of a span as u32, written out in one list: that costs about half of five calls of Wire.u32. Nearly
## every line is below 65536 and every column below 256, so the first list leaves the zero high bytes out of the
## arithmetic; the second one is Wire.u32 of the five. The numbers are never negative (see Wire.u32).
def span_bytes(file: Int, span: Source.Span) -> List[Int]
  start = span.start
  stop = span.stop
  first = start.line
  second = start.column
  third = stop.line
  fourth = stop.column
  if file < 65_536 and first < 65_536 and second < 256 and third < 65_536 and fourth < 256
    return [
      file % 256,
      file / 256,
      0,
      0,
      first % 256,
      first / 256,
      0,
      0,
      second,
      0,
      0,
      0,
      third % 256,
      third / 256,
      0,
      0,
      fourth,
      0,
      0,
      0,
    ]
  end

  [
    file % 256,
    (file / 256) % 256,
    (file / 65_536) % 256,
    file / 16_777_216,
    first % 256,
    (first / 256) % 256,
    (first / 65_536) % 256,
    first / 16_777_216,
    second % 256,
    (second / 256) % 256,
    (second / 65_536) % 256,
    second / 16_777_216,
    third % 256,
    (third / 256) % 256,
    (third / 65_536) % 256,
    third / 16_777_216,
    fourth % 256,
    (fourth / 256) % 256,
    (fourth / 65_536) % 256,
    fourth / 16_777_216,
  ]
end

## The key of a run is the keys of its spans joined with ";", so a run of one span has this key.
def span_key(file: Int, span: Source.Span) -> String
  start = span.start
  stop = span.stop
  "#{file},#{start.line},#{start.column},#{stop.line},#{stop.column}"
end

## The span with that number in the bytes. Its offsets are 0.
def at(spans: Bytes, index: Int) -> Place
  first = index * SPAN_SIZE
  start = Source.Position(offset: 0, line: number_at(spans, first + 4), column: number_at(spans, first + 8))
  stop = Source.Position(offset: 0, line: number_at(spans, first + 12), column: number_at(spans, first + 16))
  Place(file: number_at(spans, first), span: Source.Span(start: start, stop: stop))
end

## The key of the run of the spans from `start` to `stop` of the bytes.
def key_of(spans: Bytes, start: Int, stop: Int) -> String
  keys: List[String] = []
  for index in start...stop
    at = index * SPAN_SIZE
    file = number_at(spans, at)
    line = number_at(spans, at + 4)
    last = number_at(spans, at + 12)
    keys = keys.push("#{file},#{line},#{number_at(spans, at + 8)},#{last},#{number_at(spans, at + 16)}")
  end

  keys.join(";")
end

## The bytes of the run with that key.
def bytes_of(key: String) -> Bytes
  bytes: List[Int] = []
  if key != ""
    for number in key.replace(";", ",").split(",")
      bytes = bytes.concat(Wire.u32(number.to_i!))
    end
  end

  Bytes.from_list(bytes).unwrap!
end

private

def number_at(spans: Bytes, at: Int) -> Int
  spans[at] + spans[at + 1] * 256 + spans[at + 2] * 65_536 + spans[at + 3] * 16_777_216
end

def added(runs: Runs, key: String, bytes: List[Int], size: Int, is_far: Bool) -> Interned
  id = runs.starts.size - 1
  far = runs.far
  if is_far
    far = far.push(id)
  end

  made = runs.with(
    index: runs.index.put(key, id),
    starts: runs.starts.push(runs.starts[id] + size),
    chunks: Wire.add(runs.chunks, bytes),
    far: far,
  )

  Interned(runs: made, id: id)
end

# The bytes of a run. Joining u32 lists is cheaper here than pushing each byte, which was measured slower.
def run_bytes(body: List[Ir.Instr], at: Int, count: Int, files: List[Int]) -> List[Int]
  entry: List[Int] = []
  for offset in 0...count
    instr = body[at + offset]
    for span in instr.spans
      entry = entry.concat(span_bytes(files[instr.file], span))
    end
  end

  entry
end
