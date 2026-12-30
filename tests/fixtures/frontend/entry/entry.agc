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

# A program ready to join: what lowering gives, its parts, its sources with those of the constants it does not build,
# and the number of each file by its stable name.
struct Case
  program: Ir.Program
  parts: List[State.Part]
  files: Map[String, Int]
end

# `write STDLIB ROOT DIR` writes the entry of each module of the program to DIR/N, with the key N. `join STDLIB ROOT`
# reads from the standard input lines `N FILE`, takes that file as the entry of the module N, and prints for each
# whether it was refused, or whether the program that it gives is the same. Each line of `round STDLIB ROOT...` says
# whether the entries of a program give it again, and give the same entries.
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

  whole = bytes_of(Writer.write(held.program, "1")).unwrap!
  while true
    line = IO.gets
    break if !line.ok?

    words = line.unwrap!.strip.split(" ")
    changed = entries.set(words[0].to_i!, File.binread(words[1], 60_000).unwrap!)
    puts(shown(same_program(held, changed, whole)))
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

  Case(program: program.with(sources: sources), parts: parts, files: files)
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
    constants = constants.push(try Unit.of_code(held.program, alone, held.files, true))
  end

  ok(Entry.Module(part: part, code: try Unit.of_code(held.program, code, held.files, false), constants: constants))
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

# The program that the entries give, against the one that is written with no entry.
def same_program(held: Case, entries: List[Bytes], whole: Bytes) -> Result[String]
  linked = held.program.linked.unwrap!
  modules: List[Unit.Unit] = []
  constants: Map[String, Unit.Unit] = {}
  seen: Set[String] = Set.new([])
  for at in 0...entries.size
    entry = try Entry.read("#{at}", entries[at])
    file = home(held.parts[at])
    spans = try Entry.spans(entry, held.files)
    if !held.parts[at].units.empty?
      modules = modules.push(Entry.unit(entry.code, spans, held.files[file], seen.include?(file)))
      seen = seen.add(file)
    end

    for name in entry.constants.keys
      constants = constants.put(name, Entry.unit(entry.constants[name], spans, held.files[file], true))
    end
  end

  # The constants that the program builds, each with the name that its function has there.
  built = linked.codes.drop(modules.size)
  return error("another number of modules") if built.any? { |code: Ir.Code| !code.constant }

  stable: Map[String, String] = {}
  for part in held.parts
    for unit in units_of(part).drop(part.units.size)
      stable = stable.put(unit.function.function.span.inspect + unit.function.files[0], unit.function.function.name)
    end
  end

  for code in built
    named = code.units[0].function
    unit = constants[stable[named.function.span.inspect + named.files[0]]]
    modules = modules.push(Unit.named(unit, named.function.name))
  end

  joined = try bytes_of(Writer.write_units(held.program, "1", modules))
  return ok("same") if joined == whole

  ok("ANOTHER")
end

def round(root: String, settings: Env.Settings) -> Result[String]
  held = try case_of(root, settings)
  entries = try entries_of(held)
  whole = try bytes_of(Writer.write(held.program, "1"))
  same = try same_program(held, entries, whole)
  for at in 0...entries.size
    entry = try Entry.read("#{at}", entries[at])
    spans = try Entry.spans(entry, held.files)
    file = held.files[home(held.parts[at])]
    module = Entry.Module(
      part: entry.part,
      code: Entry.unit(entry.code, spans, file, false),
      constants: entry.constants.values.map { |code: Entry.Code| Entry.unit(code, spans, file, true) },
    )

    before = try module_of(held, held.parts[at])
    return ok("ANOTHER PART") if module.part != without_units(before.part)
    if [module.code].concat(module.constants) != [before.code].concat(before.constants).map(&as_read)
      return ok("ANOTHER UNIT")
    end

    return ok("ANOTHER ENTRY") if try Entry.write("#{at}", module, held.files.keys) != entries[at]
  end

  ok(same)
end

def bytes_of(written: Writer.Written) -> Result[Bytes]
  case written
    Writer.Written.Done(bytes) -> ok(bytes)
    Writer.Written.Failed(problem) -> error(problem.message)
  end
end
