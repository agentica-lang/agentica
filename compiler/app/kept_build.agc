## A compile that takes the code of the imported files that did not change from an earlier compile, as entries in
## memory (bytecode/module_entry.agc), and gives the bytes, or the problem, that a compile of the whole program gives.
## It does no I/O but what the Workspace does. No command uses it yet.
##
## A file is taken when the check cache vouches for it (modules/check_cache.agc) and there is an entry with its key
## (`key_of`). It is read from its stub and neither checked nor lowered. Any other file is compiled from its text, also
## one that the check cache vouches for: which files are taken is settled before the check.
##
## From there on nothing is repaired. When a step fails, or what the program needs is not there, `attempt` gives the
## reason and `compile` compiles the whole program from the texts with no entry: that is the one place that decides it.
## So a problem of the user is reported from here only when it is in a file that was read in full, as the check cache
## does (analysis/front.agc), and a failure that the entries cause is never shown.

import Checks from "../analysis/check_entries"
import Front from "../analysis/front"
import Unit from "../bytecode/bytecode_unit"
import Writer from "../bytecode/bytecode_writer"
import Entry from "../bytecode/module_entry"
import Checker from "../check/checker"
import Reuse from "../check/check_reuse"
import Marks from "../aot/marks"
import Failure from "../diagnostics/problem"
import Ir from "../lower/ir"
import Keep from "../lower/lower_keep"
import State from "../lower/lower_state"
import Lowering from "../lower/lowering"
import CheckCache from "../modules/check_cache"
import Env from "../modules/link_env"
import Linker from "../modules/linker"
import Modules from "../modules/modules"
import Pipeline from "pipeline"

## The result of a compile and the entries for the next one, by the key of the file. taken is how many files came from
## an entry, and whole why the program was compiled with none, "" when it was not.
struct Built
  result: Pipeline.Compiled
  entries: Map[String, Bytes]
  taken: Int
  whole: String
end

## Compiles the file at `path`, taking from `entries` what did not change. The workspace of the settings has a check
## cache.
def compile(path: String, settings: Env.Settings, entries: Map[String, Bytes]) -> Built
  attempted = attempt(path, settings, entries)
  return attempted.unwrap! if attempted.ok?

  Built(result: Pipeline.compile(path, settings), entries: entries, taken: 0, whole: attempted.message)
end

private

# The files of a walk and what is taken of them, by key.
struct Taken
  loaded: Modules.Loaded
  entries: Map[String, Entry.Entry]
  parts: Map[String, State.Part]
end

# The code of a constant of an entry, and the spans of the entry.
struct Constant
  code: Entry.Code
  spans: Entry.Numbered
end

# The units of the program in the order of the writer. constants has those of the constants that it builds, by name.
struct Encoded
  units: List[Unit.Unit]
  modules: Map[String, Unit.Unit]
  constants: Map[String, Unit.Unit]
end

def attempt(path: String, settings: Env.Settings, entries: Map[String, Bytes]) -> Result[Built]
  return error("there is no check cache") if !settings.workspace.check_cache.on

  taken = try take(path, settings, entries)
  loaded = taken.loaded
  return error("two files have one name") if one_name?(loaded)

  case Linker.link_loaded(loaded, settings)
    Linker.Linking.Failed(_) -> error("the program does not link")
    Linker.Linking.Done(linked) ->
      clean = Checks.clean_of(loaded)
      lowered = try lowered_of(taken)
      checking = Checker.check_kept(linked, settings, clean.keys, clean.constants, lowered)
      case checking
        Checker.Checking.Failed(problem) ->
          return error("a problem in a file that was not read in full") if !in_full?(taken, problem.file)

          ok(rejected(problem, entries, taken))
        Checker.Checking.Done(checked) ->
          styled = Checks.styled_modules(loaded)
          case Front.outcome_of(linked, checking, styled)
            Front.Outcome.Rejected(problem) -> ok(rejected(problem, entries, taken))
            Front.Outcome.Done(_) ->
              fresh = loaded.order
                .drop(1)
                .select do |key: String| loaded.modules[key].verified != loaded.modules[key].tree end

              Checks.enter(fresh, [], loaded, checked, settings, styled)
              built(linked, checked, settings, taken, entries)
          end
      end
  end
end

# Whether the root has the name of a file that it imports: the name has the `..` after a link that the root was typed
# with. The units, the spans and the problems name their file, so nothing after the walk can tell the two apart.
def one_name?(loaded: Modules.Loaded) -> Bool
  root = loaded.modules[loaded.order[0]]
  loaded.modules.values.any? do |module: Modules.Module|
    module.file == root.file and module.block == "" and module.key != root.key
  end
end

# Whether `file` is one of the program and was read and checked in full. A file of the prelude is not one.
def in_full?(taken: Taken, file: String) -> Bool
  named = taken.loaded.modules.values.select do |module: Modules.Module| module.file == file end
  !named.empty? and !named.any? { |module: Modules.Module| module.stubbed or taken.parts.has_key?(module.key) }
end

def rejected(problem: Failure.Problem, entries: Map[String, Bytes], taken: Taken) -> Built
  Built(result: Pipeline.Compiled.Rejected(problem), entries: entries, taken: taken.parts.size, whole: "")
end

# Walks the program until each file that was read as one to take has an entry: the tree digest and the places of the
# defaults, which the key has, are known after the walk. A walk keeps the trees of the one before.
def take(path: String, settings: Env.Settings, entries: Map[String, Bytes]) -> Result[Taken]
  wanted = Set.new(entries.keys)
  parses = Modules.no_parses()
  while true
    walked = Modules.load_kept(path, settings, wanted, parses)
    return error("the program does not load") if !walked.ok?

    loaded = walked.unwrap!.loaded
    parses = walked.unwrap!.parses
    found: Map[String, Entry.Entry] = {}
    parts: Map[String, State.Part] = {}
    missed: List[String] = []
    for key in loaded.order
      module = loaded.modules[key]
      next if !module.clean and !module.stubbed

      entry = entry_of(module, entries)
      if entry.ok?
        found = found.put(key, entry.unwrap!)
        parts = parts.put(key, try Entry.part(entry.unwrap!))
      else
        missed = missed.push(key)
      end
    end

    return ok(Taken(loaded: loaded, entries: found, parts: parts)) if missed.empty?

    for key in missed
      wanted = wanted.delete(key)
    end
  end

  error("unreachable")
end

def entry_of(module: Modules.Module, entries: Map[String, Bytes]) -> Result[Entry.Entry]
  return error("the check cache does not vouch for the file") if !module.clean

  entry = try Entry.read(key_of(module), entries[module.key])
  constants = entry.part.constants.map { |constant: State.Constant| constant.body.name }
  declared = CheckCache.constant_names(module.program).map { |name: String| "#{module.key}::#{name}" }
  return error("the entry is of another module") if entry.part.key != module.key or constants.sort != declared.sort

  ok(entry)
end

# What the code of an imported file depends on: its path, its text, its shape and all that the files below it show
# (the tree digest), and where their defaults are written, since a caller has the spans of the defaults that it takes.
# The caller of `compile` answers for the rest: the binary, the version and the environment.
def key_of(module: Modules.Module) -> String = "#{module.tree} #{module.places}"

def lowered_of(taken: Taken) -> Result[Reuse.Lowered]
  linked: Map[String, String] = {}
  for key in taken.loaded.order
    module = taken.loaded.modules[key]
    for name in CheckCache.constant_names(module.program)
      linked = linked.put("#{key}::#{name}", module.prefix + name)
    end
  end

  reads: Map[String, List[String]] = {}
  prelude: List[String] = []
  for part in taken.parts.values
    if !part.prelude.all? { |name: String| name.include?("::") }
      return error("an entry calls a prelude function by no name of one")
    end

    prelude = prelude.concat(part.prelude)
    for constant in part.constants
      if !constant.body.reads.all? { |name: String| linked.has_key?(name) }
        return error("an entry reads a constant that the program does not have")
      end

      reads = reads.put(linked[constant.body.name], constant.body.reads.map do |name: String| linked[name] end)
    end
  end

  ok(Reuse.Lowered(reads: reads, prelude: prelude))
end

# Lowers and writes a program that checked. A kernel is made from the joined functions and from the bodies of all that
# it calls, so a program with a marked function has no use for entries.
def built(
  linked: Linker.Linked,
  checked: Checker.Checked,
  settings: Env.Settings,
  taken: Taken,
  entries: Map[String, Bytes],
) -> Result[Built]
  return error("a function is marked @Native") if !Marks.of(checked).marked.empty?

  lowered = Lowering.lower_kept(linked, checked, taken.parts)
  return error("the program does not lower: #{lowered.message}") if !lowered.ok?

  program = lowered.unwrap!.program
  encoded = try encoded_of(program, taken)
  case Writer.write_units(program, settings.version, encoded.units)
    Writer.Written.Failed(problem) -> error("the writer: #{problem.message}")
    Writer.Written.Done(bytes) ->
      ok(
        Built(
          result: Pipeline.Compiled.Bytes(bytes, ""),
          entries: kept(linked, checked, lowered.unwrap!, encoded, taken, entries),
          taken: taken.parts.size,
          whole: "",
        ),
      )
  end
end

def encoded_of(program: Ir.Program, taken: Taken) -> Result[Encoded]
  linked = program.linked.unwrap!
  files = linked.numbers.files
  held: Map[String, Constant] = {}
  spans: Map[String, Entry.Numbered] = {}
  for key in taken.entries.keys
    entry = taken.entries[key]
    try Entry.check_names(entry, linked.numbers.names)
    numbered = try Entry.spans(entry, files)
    spans = spans.put(key, numbered)
    for name in entry.constants.keys
      held = held.put(name, Constant(code: entry.constants[name], spans: numbered))
    end
  end

  units: List[Unit.Unit] = []
  modules: Map[String, Unit.Unit] = {}
  constants: Map[String, Unit.Unit] = {}
  for code in linked.codes
    name = code.units[0].function.function.name
    if code.constant and held.has_key?(name)
      units = units.push(try Entry.unit(held[name].code, held[name].spans, files[code.file]))
    elsif code.constant
      unit = try Unit.of_code(program, code, files)
      units = units.push(unit)
      constants = constants.put(name, unit)
    elsif taken.entries.has_key?(code.file)
      units = units.push(try Entry.unit(taken.entries[code.file].code, spans[code.file], files[code.file]))
    else
      unit = try Unit.of_code(program, code, files)
      units = units.push(unit)
      modules = modules.put(code.file, unit)
    end
  end

  ok(Encoded(units: units, modules: modules, constants: constants))
end

# The entries for the next compile: those that were taken, and one for each other imported file that can have one.
def kept(
  linked: Linker.Linked,
  checked: Checker.Checked,
  lowered: Lowering.Kept,
  encoded: Encoded,
  taken: Taken,
  entries: Map[String, Bytes],
) -> Map[String, Bytes]
  refused = Keep.refused(linked, checked, lowered.parts)
  found: Map[String, Bytes] = {}
  for part in lowered.parts
    key = part.key
    if taken.parts.has_key?(key)
      found = found.put(key, entries[key])
    elsif taken.loaded.modules.has_key?(key) and !linked.roots.include?(key) and !refused.has_key?(key)
      entry = entry_for(lowered.program, part, key_of(taken.loaded.modules[key]), encoded)
      if entry.ok?
        found = found.put(key, entry.unwrap!)
      end
    end
  end

  found
end

def entry_for(program: Ir.Program, part: State.Part, key: String, encoded: Encoded) -> Result[Bytes]
  constants = part.constants.concat(part.regexes).flat_map do |constant: State.Constant| constant.unit.to_a end
  wide = with_files(program, part.units.concat(constants), part.key)
  files = wide.linked.unwrap!.numbers.files
  code = encoded.modules.get(part.key)
  if code.none?
    code = some(try Unit.of_code(wide, Ir.Code(file: part.key, constant: false, units: part.units), files))
  end

  units: List[Unit.Unit] = []
  for constant in constants
    known = encoded.constants.get(constant.function.function.name)
    if known.none?
      known = some(try Unit.of_code(wide, Ir.Code(file: part.key, constant: true, units: [constant]), files))
    end

    units = units.push(known.unwrap!)
  end

  Entry.write(key, Entry.Module(part: part, code: code.unwrap!, constants: units), files.keys)
end

# The program with the files of a module that it does not have: a constant that it does not build may be in one.
def with_files(program: Ir.Program, units: List[Ir.Unit], home: String) -> Ir.Program
  linked = program.linked.unwrap!
  files = linked.numbers.files
  sources = program.sources
  named = units.flat_map do |unit: Ir.Unit| [unit.function].concat(unit.blocks.values) end
  for file in named.flat_map { |function: Ir.Named| function.files }.push(home).uniq
    next if files.has_key?(file)

    files = files.put(file, files.size)
    sources = sources.push(Ir.SourceFile(file: linked.numbers.names[file], name: "", text: ""))
  end

  program.with(sources: sources, linked: some(linked.with(numbers: linked.numbers.with(files: files))))
end
