import Function from "../../../../compiler/bytecode/bytecode_function"
import Unit from "../../../../compiler/bytecode/bytecode_unit"
import Writer from "../../../../compiler/bytecode/bytecode_writer"
import Entry from "../../../../compiler/bytecode/module_entry"
import Checker from "../../../../compiler/check/checker"
import Host from "../../../../compiler/io/host"
import NativeWorkspace from "../../../../compiler/io/native_workspace"
import SaveFile from "../../../../compiler/io/save_file"
import Ir from "../../../../compiler/lower/ir"
import State from "../../../../compiler/lower/lower_state"
import Lowering from "../../../../compiler/lower/lowering"
import Env from "../../../../compiler/modules/link_env"
import Linker from "../../../../compiler/modules/linker"
import Source from "../../../../compiler/syntax/source"

# A program ready to join: what lowering gives and its parts. all is the program with the files of the constants
# that it
# does not build too, which are written in the entries, and files the number of each file there.
struct Case
  program: Ir.Program
  parts: List[State.Part]
  all: Ir.Program
  files: Map[String, Int]
end

# A constant that was read, and the spans of its entry.
struct Kept
  code: Entry.Code
  spans: Entry.Numbered
end

# `write STDLIB ROOT DIR` writes the entry of each module of the program to DIR/N, with the key N. `join STDLIB ROOT`
# reads from the standard input lines `N FILE`, takes that file as the entry of the module N, and prints for each
# whether it was refused, or whether the program that it gives is the same. Each line of `round STDLIB ROOT...` says
# whether the entries of a program give it again, and give the same entries. `pairs STDLIB ROOT` joins units that are
# not in their place.
def main() -> Void
  args = System.args()
  settings = Env.settings(NativeWorkspace.workspace(), args[1], Host.process_env()).with(version: "1")
  if args[0] == "round"
    for root in args.drop(2)
      puts("#{root} #{shown(round(root, settings))}")
    end

    return
  end

  held = case_of(args[2], settings).unwrap!
  entries = entries_of(held).unwrap!
  if args[0] == "write"
    for at in 0...entries.size
      SaveFile.bytes("#{args[3]}/#{at}", entries[at], 60_000).unwrap!
    end

    return
  end

  if args[0] == "pairs"
    for line in pairings(held, entries).unwrap!
      puts(line)
    end

    return
  end

  whole = bytes_of(Writer.write(held.program, "1")).unwrap!
  while true
    line = IO.gets
    break if !line.ok?

    words = line.unwrap!.strip.split(" ")
    changed = entries.set(words[0].to_i!, File.binread(words[1], 60_000).unwrap!)
    puts(shown(joined_from(held, changed, whole)))
  end
end

def shown(result: Result[String]) -> String
  return result.unwrap! if result.ok?

  "refused: #{result.message}"
end

def case_of(root: String, settings: Env.Settings) -> Result[Case]
  case Linker.link_file(root, settings)
    Linker.Linking.Failed(_) -> error("not linked")
    Linker.Linking.Done(linked) ->
      case Checker.check(linked, settings)
        Checker.Checking.Failed(_) -> error("not checked")
        Checker.Checking.Done(checked) ->
          case Lowering.lower_for_writer(linked, checked)
            Lowering.Lowered.Failed(_) -> error("not lowered")
            Lowering.Lowered.Done(program) -> ok(with_files(program, try Lowering.parts(linked, checked)))
          end
      end
  end
end

# A constant that the program does not build may be in a file that it does not have.
def with_files(program: Ir.Program, parts: List[State.Part]) -> Case
  numbers = program.linked.unwrap!.numbers
  files = numbers.files
  sources = program.sources
  for file in parts.map(&home).concat(parts.flat_map(&units_of).flat_map(&files_of)).uniq
    next if files.has_key?(file)

    files = files.put(file, files.size)
    sources = sources.push(Ir.SourceFile(file: numbers.names[file], name: "", text: ""))
  end

  Case(program: program, parts: parts, all: program.with(sources: sources), files: files)
end

def units_of(part: State.Part) -> List[Ir.Unit]
  part.units.concat(part.constants.concat(part.regexes).flat_map { |constant: State.Constant| constant.unit.to_a })
end

def files_of(unit: Ir.Unit) -> List[String]
  [unit.function].concat(unit.blocks.values).flat_map { |named: Ir.Named| named.files }
end

def home(part: State.Part) -> String = part.key.split("#")[0]

def entries_of(held: Case) -> Result[List[Bytes]]
  entries: List[Bytes] = []
  for at in 0...held.parts.size
    entries = entries.push(try Entry.write("#{at}", try module_of(held, held.parts[at]), held.files.keys))
  end

  ok(entries)
end

def module_of(held: Case, part: State.Part) -> Result[Entry.Module]
  code = Ir.Code(file: home(part), constant: false, units: part.units)
  constants: List[Unit.Unit] = []
  for unit in units_of(part).drop(part.units.size)
    alone = Ir.Code(file: home(part), constant: true, units: [unit])
    constants = constants.push(try Unit.of_code(held.all, alone, held.files))
  end

  signatures = part.units.map do |unit: Ir.Unit|
    Entry.Signature(name: unit.function.function.name, marked: true, unfit: some("has no C"))
  end

  unit = try Unit.of_code(held.all, code, held.files)
  ok(Entry.Module(part: part, code: unit, constants: constants, signatures: signatures))
end

def without_units(part: State.Part) -> State.Part
  part.with(units: [], constants: part.constants.map(&without_unit), regexes: part.regexes.map(&without_unit))
end

def without_unit(constant: State.Constant) -> State.Constant = constant.with(unit: none)

# An entry keeps neither the keys of the runs nor the offsets of the spans.
def as_read(unit: Unit.Unit) -> Unit.Unit
  unit.with(keys: {}, functions: unit.functions.map(&no_offsets), blocks: unit.blocks.map(&no_offsets))
end

def no_offsets(encoded: Function.Encoded) -> Function.Encoded
  span = encoded.function.span
  bare = Source.Span(start: no_offset(span.start), stop: no_offset(span.stop))
  encoded.with(function: encoded.function.with(span: bare))
end

def no_offset(place: Source.Position) -> Source.Position = place.with(offset: 0)

# The units of the program out of the entries. When `mixed`, every second module is encoded anew.
def units_from(held: Case, entries: List[Bytes], mixed: Bool) -> Result[List[Unit.Unit]]
  linked = held.program.linked.unwrap!
  files = linked.numbers.files
  units: List[Unit.Unit] = []
  constants: Map[String, Kept] = {}
  for at in 0...entries.size
    entry = try Entry.read("#{at}", entries[at])
    spans = try Entry.spans(entry, files)
    for name in entry.constants.keys
      constants = constants.put(name, Kept(code: entry.constants[name], spans: spans))
    end

    next if held.parts[at].units.empty?

    if mixed and units.size % 2 == 1
      units = units.push(try Unit.of_code(held.program, linked.codes[units.size], files))
    else
      units = units.push(try Entry.unit(entry.code, spans, files[home(held.parts[at])]))
    end
  end

  for code in linked.codes.drop(units.size)
    kept = constants.get(code.units[0].function.function.name)
    return error("a constant of the program is in no entry") if kept.none?

    units = units.push(try Entry.unit(kept.unwrap!.code, kept.unwrap!.spans, files[code.file]))
  end

  ok(units)
end

# The program of the units, against the one that is written with none.
def joined(held: Case, units: List[Unit.Unit], whole: Bytes) -> String
  case Writer.write_units(held.program, "1", units)
    Writer.Written.Failed(problem) -> "not joined: #{problem.message}"
    Writer.Written.Done(bytes) ->
      if bytes == whole
        "same"
      else
        "ANOTHER"
      end
  end
end

def joined_from(held: Case, entries: List[Bytes], whole: Bytes) -> Result[String]
  ok(joined(held, try units_from(held, entries, false), whole))
end

def round(root: String, settings: Env.Settings) -> Result[String]
  held = try case_of(root, settings)
  entries = try entries_of(held)
  whole = try bytes_of(Writer.write(held.program, "1"))
  for at in 0...entries.size
    entry = try Entry.read("#{at}", entries[at])
    try Entry.part(entry)
    spans = try Entry.spans(entry, held.files)
    file = held.files[home(held.parts[at])]
    units = [try Entry.unit(entry.code, spans, file)]
    for code in entry.constants.values
      units = units.push(try Entry.unit(code, spans, file))
    end

    module = Entry.Module(part: entry.part, code: units[0], constants: units.drop(1), signatures: entry.signatures)
    before = try module_of(held, held.parts[at])
    return ok("ANOTHER PART") if module.part != without_units(before.part)
    return ok("ANOTHER UNIT") if units != [before.code].concat(before.constants).map(&as_read)
    return ok("ANOTHER ENTRY") if try Entry.write("#{at}", module, held.files.keys) != entries[at]
  end

  mixed = joined(held, try units_from(held, entries, true), whole)
  return ok("MIXED #{mixed}") if mixed != "same"

  joined_from(held, entries, whole)
end

# What the writer says of the units with two of them exchanged, the first two and the last two, with one less, and with
# one of another file.
def pairings(held: Case, entries: List[Bytes]) -> Result[List[String]]
  units = try units_from(held, entries, false)
  whole = try bytes_of(Writer.write(held.program, "1"))
  last = units.size - 1
  wrong = [
    units.set(0, units[1]).set(1, units[0]),
    units.set(last, units[last - 1]).set(last - 1, units[last]),
    units.drop(1),
    units.set(0, units[0].with(file: units[0].file + 1)),
  ]

  ok(wrong.map do |changed: List[Unit.Unit]| joined(held, changed, whole) end)
end

def bytes_of(written: Writer.Written) -> Result[Bytes]
  case written
    Writer.Written.Done(bytes) -> ok(bytes)
    Writer.Written.Failed(problem) -> error(problem.message)
  end
end
