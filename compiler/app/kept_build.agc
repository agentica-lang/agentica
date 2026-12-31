## A compile that takes the code of the imported files that did not change from an earlier compile, as entries
## (bytecode/module_entry.agc), and gives the bytes, or the problem, that a compile of the whole program gives. The
## caller keeps the entries (app/kept_pipeline.agc); all other I/O is that of the Workspace. The test files of a folder
## are compiled together with the same steps (bdd/bdd_group.agc).
##
## A file is taken when the check cache vouches for it (modules/check_cache.agc) and there is an entry with its key
## (`key_of`). It is read from its stub and neither checked nor lowered. Any other file is compiled from its text, also
## one that the check cache vouches for: which files are taken is settled before the check.
##
## From there on nothing is repaired. When a step fails, or what the program needs is not there, `compile` gives the
## reason, and the caller compiles the whole program from the texts with no entry. So a problem of the user is reported
## from here only when it is in a file that was read in full, as the check cache does (analysis/front.agc), and a
## failure that the entries cause is never shown.

import Checks from "../analysis/check_entries"
import Front from "../analysis/front"
import Unit from "../bytecode/bytecode_unit"
import Writer from "../bytecode/bytecode_writer"
import Entry from "../bytecode/module_entry"
import Checker from "../check/checker"
import Reuse from "../check/check_reuse"
import Bodies from "../aot/bodies"
import Marks from "../aot/marks"
import Problems from "../diagnostics/problem"
import Ir from "../lower/ir"
import Keep from "../lower/lower_keep"
import State from "../lower/lower_state"
import Lowering from "../lower/lowering"
import CheckCache from "../modules/check_cache"
import Env from "../modules/link_env"
import Linker from "../modules/linker"
import Modules from "../modules/modules"

## The entries that the caller has, by the key of the file. `has` may be wrong: `read` then gives an error. `compiler`
## says in one line what the caller compiles with; an entry is for that alone.
struct Entries
  compiler: String
  has: Fn[String, Bool]
  read: Fn[String, Result[Bytes]]
end

## A program: its bytes, its modules, the files that came from an entry, and an entry for each other file that can have
## one. program has a body for each function that its kernels are made from, and no other (aot/bodies.agc).
struct Built
  bytes: Bytes
  marks: Marks.Marks
  program: Ir.Program
  modules: List[Linker.LinkedModule]
  taken: List[String]
  entries: Map[String, Bytes]
end

## Whole says why the program must be compiled whole. `suspects` are the files that were to come from entries: when the
## whole program then compiles, one of those is at fault.
enum Compiled
  Program(Built)
  Rejected(Problems.Problem, Int)
  Whole(String, List[String])
end

## A compile, and the trees that the next one may take.
struct Shared
  compiled: Compiled
  parses: Modules.Parses
end

## The files of a walk and what is taken of them, by key.
struct Taken
  roots: Modules.Roots
  parses: Modules.Parses
  entries: Map[String, Entry.Entry]
  parts: Map[String, State.Part]
end

## The units of the program in the order of the writer. modules has those that were made now, by key, and constants
## those of the constants that it builds, by name.
struct Encoded
  units: List[Unit.Unit]
  modules: Map[String, Unit.Unit]
  constants: Map[String, Unit.Unit]
end

## A program that was lowered, with what was taken for it and its units.
struct Coded
  front: Front.Checked
  taken: Taken
  lowered: Lowering.Kept
  encoded: Encoded
end

## Compiles the file at `path`, taking from `entries` what did not change and from `parses` the trees of the files that
## have the same text. The workspace of the settings has a check cache.
def compile(path: String, settings: Env.Settings, entries: Entries, parses: Modules.Parses) -> Shared
  if !settings.workspace.check_cache.on
    return Shared(compiled: Compiled.Whole("there is no check cache", []), parses: parses)
  end

  asked: ATS[String, Bool] = ATS.new()
  load = ->(only: Fn[String, Bool], trees: Modules.Parses) { Modules.load_kept(path, settings, only, trees) }
  walked = take(load, entries, parses, asked)
  return Shared(compiled: Compiled.Whole(walked.message, asked.keys), parses: parses) if !walked.ok?

  Shared(compiled: compile_taken(walked.unwrap!, settings, entries), parses: walked.unwrap!.parses)
end

## Loads a program with `load`, which gets the files that it may take from their stubs, until each file that was read
## as one to take has an entry: the tree digest and the places of the defaults, which the key has, are known after the
## walk. A walk keeps the trees of the one before, and an entry that was read is not read again. `asked` gets the files
## that a walk may have taken from their stubs.
def take(
  load: Fn[Fn[String, Bool], Modules.Parses, Result[Modules.Group]],
  entries: Entries,
  before: Modules.Parses,
  asked: ATS[String, Bool],
) -> Result[Taken]
  parses = before
  read: Map[String, Read] = {}
  missed: Set[String] = Set.new([])
  while true
    without = missed
    only = ->(key: String) { !without.include?(key) and wanted?(entries, asked, key) }
    walked = load.call(only, parses)
    return error("the program does not load") if !walked.ok?

    loaded = walked.unwrap!.roots.loaded
    parses = walked.unwrap!.parses
    found: Map[String, Entry.Entry] = {}
    parts: Map[String, State.Part] = {}
    for key in loaded.order
      module = loaded.modules[key]
      next if !module.clean and !module.stubbed

      known = read.get(key)
      if known.none? or known.unwrap!.key != key_of(module, entries)
        entry = entry_of(module, entries)
        if !entry.ok?
          missed = missed.add(key)
          next
        end

        known = some(entry.unwrap!)
        read = read.put(key, known.unwrap!)
      end

      found = found.put(key, known.unwrap!.entry)
      parts = parts.put(key, known.unwrap!.part)
    end

    if missed.size == without.size
      return ok(Taken(roots: walked.unwrap!.roots, parses: parses, entries: found, parts: parts))
    end
  end

  error("unreachable")
end

## Whether two files have one name: a root has the `..` after a link that it was typed with. The units, the spans and
## the problems name their file, so nothing after the walk can tell the two apart.
def one_name?(loaded: Modules.Loaded) -> Bool
  files = loaded.modules.values.select { |module: Modules.Module| module.block == "" }
  Set.new(files.map { |module: Modules.Module| module.file }).size != files.size
end

## Checks a program that was linked from the files of `taken`, or from some of them, as Front.check_file does, and
## enters in the check cache the files that were read in full. An error when a problem may come from what was taken.
def check(linked: Linker.Linked, settings: Env.Settings, taken: Taken) -> Result[Front.Outcome]
  loaded = taken.roots.loaded
  clean = Checks.clean_of(loaded)
  checking = Checker.check_kept(linked, settings, clean.keys, clean.constants, try lowered_of(within(taken, linked)))
  case checking
    Checker.Checking.Failed(problem) ->
      return error("a problem in a file that was not read in full") if !in_full?(taken, problem.file)

      ok(Front.Outcome.Rejected(problem))
    Checker.Checking.Done(checked) ->
      styled = Checks.styled_modules(loaded)
      outcome = Front.outcome_of(linked, checking, styled)
      case outcome
        Front.Outcome.Done(_) ->
          keys = Set.new(linked.modules.map { |module: Linker.LinkedModule| module.key })
          fresh = loaded.order.select do |key: String|
            (
              keys.include?(key) and
              !linked.roots.include?(key) and
              loaded.modules[key].verified != loaded.modules[key].tree
            )
          end

          Checks.enter(fresh, [], loaded, checked, settings, styled)
        Front.Outcome.Rejected(_) -> outcome = outcome
      end

      ok(outcome)
  end
end

## Lowers a program that checked and encodes what was not taken.
def code(front: Front.Checked, taken: Taken) -> Result[Coded]
  own = within(taken, front.linked)
  lowered = Lowering.lower_kept(front.linked, front.checked, own.parts)
  return error("the program does not lower: #{lowered.message}") if !lowered.ok?

  encoded = try encoded_of(lowered.unwrap!.program, own)
  ok(Coded(front: front, taken: own, lowered: lowered.unwrap!, encoded: encoded))
end

## What the check of the program takes from the parts in place of their texts.
def lowered_of(taken: Taken) -> Result[Reuse.Lowered]
  linked: Map[String, String] = {}
  for key in taken.roots.loaded.order
    module = taken.roots.loaded.modules[key]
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

## `program` with what app/kernels.agc reads of it: its functions, and to make C the bodies of the kernels.
def with_kernels(program: Ir.Program, units: List[Unit.Unit], marks: Marks.Marks, aot: Env.Aot) -> Result[Ir.Program]
  case aot
    Env.Aot.Off -> ok(program)
    Env.Aot.Denied(_) -> Bodies.with_bodies(program, units, Set.new([]))
    Env.Aot.Build(_, _, _) -> Bodies.with_bodies(program, units, marks.marked)
  end
end

## The marks of the program, also those in the files that were taken.
def marks_of(coded: Coded) -> Marks.Marks
  linked = coded.lowered.names.linked
  kept = coded.taken.entries.values.flat_map do |entry: Entry.Entry|
    entry.signatures.map { |signature: Entry.Signature| signature.with(name: linked[signature.name]) }
  end

  Marks.of(coded.front.checked, kept)
end

## An entry for each imported file that was not taken and can have one.
def entries_of(coded: Coded, entries: Entries) -> Map[String, Bytes]
  linked = coded.front.linked
  parts = coded.lowered.parts
  modules = coded.taken.roots.loaded.modules
  refused = Keep.refused(linked, coded.front.checked, parts)
  checked: Map[String, Linker.LinkedModule] = {}
  for module in coded.front.checked.program
    checked = checked.put(module.key, module)
  end

  found: Map[String, Bytes] = {}
  for part in parts
    key = part.key
    next if coded.taken.parts.has_key?(key) or !modules.has_key?(key) or modules[key].tested
    next if linked.roots.include?(key) or refused.has_key?(key)

    signatures = Marks.signatures(coded.front.checked, checked[key], coded.lowered.names.stable)
    entry = entry_for(coded.lowered.program, part, key_of(modules[key], entries), coded.encoded, signatures)
    if entry.ok?
      found = found.put(key, entry.unwrap!)
    end
  end

  found
end

private

# An entry that was read, with its key.
struct Read
  key: String
  entry: Entry.Entry
  part: State.Part
end

# The code of a constant of an entry, and the spans of the entry.
struct Constant
  code: Entry.Code
  spans: Entry.Numbered
end

# Whether `file` is one of the program and was read and checked in full. A file of the prelude is not one.
def in_full?(taken: Taken, file: String) -> Bool
  named = taken.roots.loaded.modules.values.select do |module: Modules.Module| module.file == file end
  !named.empty? and !named.any? { |module: Modules.Module| module.stubbed or taken.parts.has_key?(module.key) }
end

def wanted?(entries: Entries, asked: ATS[String, Bool], key: String) -> Bool
  return false if !entries.has.call(key)

  ATS.put(asked, key, true)
  true
end

def entry_of(module: Modules.Module, entries: Entries) -> Result[Read]
  return error("the check cache does not vouch for the file") if !module.clean

  key = key_of(module, entries)
  entry = try Entry.read(key, try entries.read.call(module.key))
  constants = entry.part.constants.map { |constant: State.Constant| constant.body.name }
  declared = CheckCache.constant_names(module.program).map { |name: String| "#{module.key}::#{name}" }
  return error("the entry is of another module") if entry.part.key != module.key or constants.sort != declared.sort

  ok(Read(key: key, entry: entry, part: try Entry.part(entry)))
end

# What the code of an imported file depends on: what it is compiled with, its path, its text, its shape and all that
# the files below it show (the tree digest), and where their defaults are written, since a caller has the spans of the
# defaults that it takes.
def key_of(module: Modules.Module, entries: Entries) -> String = "#{entries.compiler} #{module.tree} #{module.places}"

# `taken` with the entries of the modules of `linked` alone.
def within(taken: Taken, linked: Linker.Linked) -> Taken
  entries: Map[String, Entry.Entry] = {}
  parts: Map[String, State.Part] = {}
  for module in linked.modules
    if taken.entries.has_key?(module.key)
      entries = entries.put(module.key, taken.entries[module.key])
      parts = parts.put(module.key, taken.parts[module.key])
    end
  end

  taken.with(entries: entries, parts: parts)
end

def compile_taken(taken: Taken, settings: Env.Settings, entries: Entries) -> Compiled
  loaded = taken.roots.loaded
  return Compiled.Whole("two files have one name", []) if one_name?(loaded)

  case Linker.link_loaded(loaded, settings)
    Linker.Linking.Failed(_) -> Compiled.Whole("the program does not link", taken.parts.keys)
    Linker.Linking.Done(program) ->
      done = compile_linked(program, settings, taken, entries)
      return done.unwrap! if done.ok?

      Compiled.Whole(done.message, taken.parts.keys)
  end
end

def compile_linked(program: Linker.Linked, settings: Env.Settings, taken: Taken, entries: Entries) -> Result[Compiled]
  case try check(program, settings, taken)
    Front.Outcome.Rejected(problem) -> ok(Compiled.Rejected(problem, taken.parts.size))
    Front.Outcome.Done(front) ->
      coded = try code(front, taken)
      case Writer.write_units(coded.lowered.program, settings.version, coded.encoded.units)
        Writer.Written.Failed(problem) -> error("the writer: #{problem.message}")
        Writer.Written.Done(bytes) ->
          marks = marks_of(coded)
          lowered = coded.lowered.program
          if !marks.marked.empty?
            lowered = try with_kernels(lowered, coded.encoded.units, marks, settings.aot)
          end

          ok(
            Compiled.Program(
              Built(
                bytes: bytes,
                marks: marks,
                program: lowered,
                modules: program.modules,
                taken: taken.parts.keys,
                entries: entries_of(coded, entries),
              ),
            ),
          )
      end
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

def entry_for(
  program: Ir.Program,
  part: State.Part,
  key: String,
  encoded: Encoded,
  signatures: List[Entry.Signature],
) -> Result[Bytes]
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

  module = Entry.Module(part: part, code: code.unwrap!, constants: units, signatures: signatures)
  Entry.write(key, module, files.keys)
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
