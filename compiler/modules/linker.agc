## The module linker: loads the root file and its imports (modules.agc) and rewrites them into one program
## (rewrite.agc).

import NativeLibrary from "../packages/native_library"
import Ast from "../syntax/ast"
import T from "../syntax/types"
import Declarations from "declarations"
import ImportUse from "import_use"
import Env from "link_env"
import Failure from "link_failure"
import Modules from "modules"
import Resolve from "resolve"
import Rewrite from "rewrite"

## One file of the linked program: its stored name (Module.name: the path from the root folder, which the bytecode
## keeps, or `key@version/path` for a file of a package), its source text (for the help of the checker), its
## declarations with linked names and without exports, in the order of the file. first_id and next_id bound the node
## ids of the file (its imports and exports count too, so the declarations leave gaps). aliases maps each import alias
## the file wrote to the key of the module it names, so a type of another file can be printed as the file writes it
## (`Models.User`, `agentica type-at`). parsed is the file as the parser gave it: the linker drops the `export` of a
## declaration and with it the `##` doc that sits on the export, so the docs of a file (`agentica type-at`) are read
## from here. named maps each local name of an import list (`create` of `import {make as create} from "models"`) to
## the linked name of what it stands for (`@2::make`), so a query can tell which declaration an imported name selects.
## reexported does the same for the names the file re-exports (`export Url.parse`): the linked name of the original.
## watched are the files of its package that its extern functions may open (the bytecode cache watches them), and
## probed the paths whose presence chose a library for them (the cache notes whether each exists).
## blank_line_after_end says that the manifest of its project asks for an empty line after every bare `end`, and
## max_line_width is the longest line it allows, 0 for no limit (check_style.agc). stubbed says that
## `declarations` come from the stub of the check cache (check_cache.agc), which blanks the value of a long constant
## that is more than one literal (`kept_value?`).
## styled says that the file is known to follow the rule of blank_line_after_end (Modules.Module).
## block is the name of the module block this module is, "" for a file: a block is a module of its own, with the
## `file` and `text` of the file that holds it, its own key (`home_key`) and `parsed` the block alone.
## package is the local name of the package the file belongs to, "" for a file of the project.
## tested says that the file was read as a test file, and host that the module is a `host module` (Modules.Module).
## imports has the key of each import line, in order (Modules.Module), and native_files the native libraries of its
## manifest that are a file, by the path that the program opens.
struct LinkedModule
  key: String
  file: String
  name: String
  prefix: String
  first_id: Int
  next_id: Int
  text: String
  declarations: List[Ast.Decl]
  aliases: Map[String, String]
  named: Map[String, String]
  reexported: Map[String, String]
  parsed: Ast.Program
  watched: List[String]
  probed: List[String]
  blank_line_after_end: Bool
  max_line_width: Int
  stubbed: Bool
  styled: Bool = false
  block: String
  package: String = ""
  tested: Bool = false
  host: Bool = false
  imports: List[String] = []
  native_files: List[String] = []
end

## A linked program: the root file as parsed (its id, span and module doc), the folder of the root file, the files with
## the root first, each file before the files its imports read, and ids, the number of node ids the checker must make
## room for: the ids of the parser, and as many again when a file declares a constant, because the linker gives the
## receiver of a rewritten NAME.method(...) the id of the call plus the number of ids of the program
## (Rewrite.rewrite_constant_member). receivers is the first of those extra ids (the highest id of the parser), or -1
## when no file declares a constant. files has the ids of each file (`id_ranges`). roots are the keys of the modules
## that are roots: the first file for `link_file`, each root that linked for `link_programs`. The checker checks the
## `main` of those and no other.
struct Linked
  root: Ast.Program
  root_dir: String
  modules: List[LinkedModule]
  ids: Int
  receivers: Int
  files: List[IdRange]
  roots: List[String]
end

## Node ids in use, from `first` to before `next`. place is what `first` is when every file is parsed anew, one after
## the other from 0: the trees that a walk was given (Modules.Parses) keep the ids they have, with gaps between them.
## file is the place of its file in Linked.files, or -1, which only `id_ranges` sets.
struct IdRange
  first: Int
  next: Int
  place: Int
  file: Int = -1
end

## The result of linking: the program, or the first failure.
enum Linking
  Done(Linked)
  Failed(Failure.Failure)
end

## A root that link_programs left out: the path as it was given, and the first failure of its own file or of a file it
## reaches.
struct Left
  root: String
  failure: Failure.Failure
end

## The result of linking several roots: the program of the roots that linked (`none` when none did) and the roots that
## were left out, in the order given. reached maps the key of each root of the program to the keys of the modules it
## reaches, itself first, in the order `link_file` gives them.
struct Programs
  linked: Optional[Linked]
  skipped: List[Left]
  reached: Map[String, List[String]]
end

## Links the file at path, with the std/ sources of settings.std and the environment of settings.env.
def link_file(path: String, settings: Env.Settings) -> Linking = link_file_with(path, settings, Modules.no_parses())

## Every id below `count` that a node of the program or a copy of one may have: the ids of the files, those of the
## receivers of each file (Linked.ids), and those of the copies and the prelude, which the checker makes from twice the
## ids of the parser on. sizes has how many ids a file has when its whole text is parsed, by its first id, for a file
## that was parsed from a stub.
def id_ranges(linked: Linked, count: Int, sizes: Map[Int, Int] = {}) -> List[IdRange]
  top = linked.ids
  if linked.receivers >= 0
    top = linked.receivers
  end

  files: List[IdRange] = []
  placed = 0
  for range in linked.files
    files = files.push(range.with(file: files.size, place: placed))
    placed += sizes.get(range.first, range.next - range.first)
  end

  receivers = files.map do |file: IdRange|
    file.with(first: top + file.first, next: top + file.next, place: placed + file.place)
  end

  made = IdRange(first: top * 2, next: count, place: placed * 2)
  used = files.concat(receivers).push(made).select do |range: IdRange| range.first < count end
  used.map do |range: IdRange| range.with(next: [range.next, count].min.unwrap!) end
end

## The ranges of `id_ranges` that have an id, in the order that `file_of` needs.
def by_first(ranges: List[IdRange]) -> List[IdRange]
  ranges.select { |range: IdRange| range.next > range.first }.sort_by { |range: IdRange| range.first }
end

## The place in Linked.files of the file that a node is in, or -1 for a node of no file (a copy that the checker made).
def file_of(ranges: List[IdRange], id: Int) -> Int
  at = range_at(ranges, id)
  return -1 if at < 0

  ranges[at].file
end

## The place in `ranges`, which are those of `by_first`, of the one that has `id`, or -1.
def range_at(ranges: List[IdRange], id: Int) -> Int
  low = 0
  high = ranges.size
  while low < high
    middle = (low + high) / 2
    if ranges[middle].next <= id
      low = middle + 1
    else
      high = middle
    end
  end

  return -1 if low == ranges.size or id < ranges[low].first

  low
end

## The program in the form the checker reads: the declarations of every file in one list, with the id, span and module
## doc of the root.
def program(linked: Linked) -> Ast.Program
  declarations: List[Ast.Decl] = []
  for module in linked.modules
    declarations = declarations.concat(module.declarations)
  end

  Ast.Program(
    id: linked.root.id,
    declarations: declarations,
    module_doc: linked.root.module_doc,
    span: linked.root.span,
  )
end

## The key of the file that holds `module`: its own key, or for a module block the key of its file
## (Modules.block_key), so a query names the file and never the block.
def home_key(module: LinkedModule) -> String
  return module.key if module.block == ""

  module.key.slice(0, module.key.length - module.block.length - 1)
end

## The linked name of the module block `module` among `modules` (`@2::Counter`: the prefix of its file and its name),
## which `reexported` holds for a file that re-exports the block (`export Agents.Counter`); "" for a file.
def block_name(modules: List[LinkedModule], module: LinkedModule) -> String
  return "" if module.block == ""

  for file in modules
    return "#{file.prefix}#{module.block}" if file.key == home_key(module)
  end

  ""
end

## The "@N::" prefix of each file that the root file imports under an alias, to that alias, so a type of such a file
## is written `Models.User`, as the root file writes it. Aliases are visited in order, so the first of two aliases
## for one file wins. A type that such a file re-exports (`export Models.User`) is written through the alias of the
## file that re-exports it, so the map holds its whole linked name too (`@2::User`), unless the root file imports
## its own file under an alias. When two files re-export the same type, the alphabetically first alias is the one
## written. The `focus` module (the first, for a query) may be a module block (At.focus): its own types are written
## bare, as it writes them, and those of the other blocks of its file through their names (`Counter.Msg`). A block
## of a file imported under an alias is written through both (`Agents.Counter.Msg`), unless the root file names the
## block itself, and so is a block that such a file re-exports (`export Agents.Counter`). A builtin type that a std/
## module re-exports maps to its whole text: the name of an import list (`Request`), else the alias and the member
## (`H.Request`).
def written_prefixes(modules: List[LinkedModule], focus: LinkedModule) -> Map[String, String]
  written: Map[String, String] = {}
  aliases = focus.aliases
  here = focus.key
  for alias in aliases.keys.sort
    for module in modules
      named = module.key == aliases[alias] and module.key != here
      if named and module.prefix != "" and !written.has_key?(module.prefix)
        written = written.put(module.prefix, alias)
      end
    end
  end

  for alias in aliases.keys.sort
    for module in modules
      inner = module.block != "" and home_key(module) == aliases[alias]
      if inner and !written.has_key?(module.prefix)
        written = written.put(module.prefix, "#{alias}.#{module.block}")
      end
    end
  end

  blocks: Map[String, String] = {}
  for module in modules
    if module.block != ""
      blocks = blocks.put(block_name(modules, module), module.prefix)
    end
  end

  for alias in aliases.keys.sort
    for module in modules
      if module.key == aliases[alias]
        for name in module.reexported.keys.sort
          block = blocks.get(module.reexported[name])
          if block.some? and !written.has_key?(block.unwrap!)
            written = written.put(block.unwrap!, "#{alias}.#{name}")
          end
        end
      end
    end
  end

  # A builtin type that a std/ module re-exports has no prefix: it is written as the root file imported it by name
  # (`Request`), else through the alias of the std module (`HTTP.Request`).
  named = focus.named
  for local in named.keys.sort
    if T.REEXPORTED_TYPES.has_key?(named[local]) and !written.has_key?(named[local])
      written = written.put(named[local], local)
    end
  end

  for alias in aliases.keys.sort
    for module in modules
      if module.key == aliases[alias]
        for name in module.reexported.keys.sort
          original = module.reexported[name]
          if T.REEXPORTED_TYPES.has_key?(original) and !written.has_key?(original)
            written = written.put(original, "#{alias}.#{name}")
          elsif !written.has_key?(original) and !written.has_key?(prefix_of(original))
            written = written.put(original, alias)
          end
        end
      end
    end
  end

  written
end

## `written_prefixes` of `file` plus the std/ modules that write their types through the module name
## (T.reexporting_stem): by alias `W.RequestBody`, by name only what it names (the rest bare), else `HTTP.RequestBody`.
## A file that binds the stem to something else gets builtin names (`HttpWire.Request`) and bare names.
def std_written(modules: List[LinkedModule], file: String) -> Map[String, String]
  found = modules.select do |module: LinkedModule| module.file == file end
  return {} if found.size == 0

  here = found[0]
  written = written_prefixes(modules, here)
  for module in modules
    stem = T.reexporting_stem(module.key)
    next if stem == "" or module.key == here.key or module.prefix == ""

    elsewhere = here.aliases.get(stem, module.key) != module.key or here.named.has_key?(stem)
    named = here.named.values.any? do |linked: String|
      linked.start_with?(module.prefix) or T.REEXPORTED_TYPES.get(linked, "").start_with?("#{stem}.")
    end

    if !written.has_key?(module.prefix)
      alias = stem
      if elsewhere or named
        alias = ""
      end

      written = written.put(module.prefix, alias)
    end

    for original in T.REEXPORTED_TYPES.keys
      canonical = T.REEXPORTED_TYPES[original]
      if canonical.start_with?("#{stem}.") and !written.has_key?(original) and (elsewhere or named)
        member = canonical.split(".")[1]
        if elsewhere
          member = original
        end

        written = written.put(original, member)
      end
    end
  end

  written_apart(modules, here, written)
end

# A re-exported std/ type that `written` writes with a bare name that a user type the file sees also has (its own, or
# one of a file it imports) is written as the builtin (`HttpWire.Request`).
def written_apart(modules: List[LinkedModule], here: LinkedModule, written: Map[String, String]) -> Map[String, String]
  bare = T.REEXPORTED_TYPES.keys.filter do |original: String|
    !T.to_text_as(T.Type.Struct(original, []), written).include?(".") and written.has_key?(original)
  end

  return written if bare.size == 0

  seen: List[String] = []
  for module in modules
    if module.key == here.key or (!module.key.start_with?("std/") and imported?(here, module))
      for decl in module.declarations
        seen = seen.push(declared_name(decl))
      end
    end
  end

  apart = written
  for original in bare
    if seen.include?(T.to_text_as(T.Type.Struct(original, []), written))
      apart = apart.put(original, original)
    end
  end

  apart
end

def imported?(here: LinkedModule, module: LinkedModule) -> Bool
  (
    here.aliases.values.include?(module.key) or
    here.named.values.any? do |linked: String| module.prefix != "" and linked.start_with?(module.prefix) end
  )
end

def declared_name(decl: Ast.Decl) -> String
  case decl
    Ast.Decl.Struct(node) -> T.display_name(node.name)
    Ast.Decl.Enum(node) -> T.display_name(node.name)
    _ -> ""
  end
end

## The prefix of a linked name: "@2::" of "@2::User", "" for a bare name.
def prefix_of(name: String) -> String = name.slice(0, name.length - T.display_name(name).length)

## Links several roots into one program with shared tables (docs/grammar/06b-builtins.md): a module that two
## roots reach is linked once, and every module, the roots too, has the prefix "@N::", so two roots may declare `main`.
## A root is a transaction. If its own file or a file it reaches does not lex, parse or link, the root is left out and
## none of its modules stays, but the modules an earlier root linked do; a module whose rewrite failed is remembered,
## so a later root that reaches it is left out with the same failure. The modules are in the order of the roots, and
## those of one root in the order of its imports, as `link_file` gives them, so a module that two roots reach comes
## with the first. The first failure of a root is the one `link_file` gives it.
def link_programs(roots: List[String], settings: Env.Settings, parses: Modules.Parses) -> Programs
  link_roots(Modules.load_roots(roots, settings, parses), settings)
end

## Links roots that were loaded (Modules.load_roots): the second half of `link_programs`.
def link_roots(many: Modules.Roots, settings: Env.Settings) -> Programs
  loaded = many.loaded
  ids = 0
  if loaded.order.size > 0
    ids = parser_ids(loaded)
  end

  root_keys = many.entries.map do |entry: Modules.Entry| entry.key end
  pool = Pool(kept: [], held: {}, made: {}, failed: {})
  skipped: List[Left] = []
  kept: List[Modules.Entry] = []
  for entry in many.entries
    case entry.failure
      some(failure) -> skipped = skipped.push(Left(root: entry.typed, failure: failure))
      none ->
        admitted = admit(loaded, settings, ids, pool, entry.key, root_keys)
        pool = admitted.pool
        case admitted.failure
          some(failure) -> skipped = skipped.push(Left(root: entry.typed, failure: failure))
          none -> kept = kept.push(entry)
        end
    end
  end

  return Programs(linked: none, skipped: skipped, reached: {}) if kept.size == 0

  together = Linked(
    root: loaded.modules[kept[0].key].program,
    root_dir: kept[0].root_dir,
    modules: pool.kept,
    ids: id_count(loaded),
    receivers: receivers_at(loaded),
    files: files_of(loaded),
    roots: kept.map do |entry: Modules.Entry| entry.key end,
  )

  reaches: Map[String, List[String]] = {}
  for key in together.roots
    reaches = reaches.put(key, reached(loaded, key))
  end

  Programs(linked: some(together), skipped: skipped, reached: reaches)
end

## Links files that were loaded (Modules.load_with): the second half of `link_file`.
def link_loaded(loaded: Modules.Loaded, settings: Env.Settings) -> Linking
  files = rewrite_all(loaded, settings, loaded.order.take(1))
  if files.ok?
    root = loaded.modules[loaded.order[0]].program
    return Linking.Done(
      Linked(
        root: root,
        root_dir: loaded.root_dir,
        modules: files.unwrap!,
        ids: id_count(loaded),
        receivers: receivers_at(loaded),
        files: files_of(loaded),
        roots: [loaded.order[0]],
      ),
    )
  end

  Linking.Failed(Failure.unpack_failure(files.message))
end

private

# What link_programs knows while it admits the roots one after the other: the modules kept, in order, and by key; the
# modules rewritten so far (a root that fails may leave some, which a later root reuses); and the modules whose
# rewrite failed, with the failure.
struct Pool
  kept: List[LinkedModule]
  held: Map[String, Bool]
  made: Map[String, LinkedModule]
  failed: Map[String, Failure.Failure]
end

# A pool after one root, and why the root was left out (`none` when it was kept).
struct Admission
  pool: Pool
  failure: Optional[Failure.Failure]
end

# The root `key` and the files it reaches, in the order `link_file` lists them: the file, then the files of its first
# import with theirs, then the second, and so on, each once.
def reached(loaded: Modules.Loaded, key: String) -> List[String]
  order: List[String] = []
  seen: Map[String, Bool] = {}
  pending = [key]
  while pending.size > 0
    here = pending[pending.size - 1]
    pending = pending.take(pending.size - 1)
    next if seen.has_key?(here)

    seen = seen.put(here, true)
    order = order.push(here)
    for imported in loaded.modules[here].imports.reverse
      if !seen.has_key?(imported)
        pending = pending.push(imported)
      end
    end
  end

  order
end

# Rewrites the files of the root `key` that the pool does not hold. When every one rewrites, they join the pool; the
# first that does not is the failure of the root, and the pool keeps what it learned (the files rewritten, the
# failure). `roots` are the files the command asked about (see `rewrite_module`).
def admit(
  loaded: Modules.Loaded,
  settings: Env.Settings,
  ids: Int,
  pool: Pool,
  key: String,
  roots: List[String],
) -> Admission
  fresh: List[LinkedModule] = []
  made = pool.made
  failed = pool.failed
  for file in reached(loaded, key)
    if pool.held.has_key?(file)
      next
    elsif failed.has_key?(file)
      return Admission(pool: pool.with(made: made), failure: some(failed[file]))
    elsif made.has_key?(file)
      fresh = fresh.push(made[file])
    else
      rewritten = rewrite_module(loaded, settings, ids, file, roots)
      if !rewritten.ok?
        failure = Failure.unpack_failure(rewritten.message)
        return Admission(pool: pool.with(made: made, failed: failed.put(file, failure)), failure: some(failure))
      end

      made = made.put(file, rewritten.unwrap!)
      fresh = fresh.push(rewritten.unwrap!)
    end
  end

  held = pool.held
  for module in fresh
    held = held.put(module.key, true)
  end

  Admission(pool: Pool(kept: pool.kept.concat(fresh), held: held, made: made, failed: failed), failure: none)
end

# The ids of the parser end at the highest next_free_id of the files. The files are numbered one after the other in the
# order of loaded.order unless a walk kept some trees of an earlier one (Modules.Parses), which leaves gaps.
def parser_ids(loaded: Modules.Loaded) -> Int
  ids = 0
  for key in loaded.order
    next = Ast.next_free_id(loaded.modules[key].program)
    if next > ids
      ids = next
    end
  end

  ids
end

# The ids of each file, in the order of the walk. A module block has ids of its file.
def files_of(loaded: Modules.Loaded) -> List[IdRange]
  files: List[IdRange] = []
  place = 0
  for key in loaded.order
    module = loaded.modules[key]
    if module.block == ""
      next_id = Ast.next_free_id(module.program)
      files = files.push(IdRange(first: module.first_id, next: next_id, place: place))
      place += next_id - module.first_id
    end
  end

  files
end

def id_count(loaded: Modules.Loaded) -> Int
  for key in loaded.order
    return parser_ids(loaded) * 2 if loaded.modules[key].names.values.any? do |kind| Declarations.constant?(kind) end
  end

  parser_ids(loaded)
end

# Where the receivers of rewritten constant members start (the room id_count made), or -1 when there is none.
def receivers_at(loaded: Modules.Loaded) -> Int
  return parser_ids(loaded) if id_count(loaded) > parser_ids(loaded)

  -1
end

def rewrite_all(loaded: Modules.Loaded, settings: Env.Settings, roots: List[String]) -> Result[List[LinkedModule]]
  out: List[LinkedModule] = []
  ids = parser_ids(loaded)
  for key in loaded.order
    module = try rewrite_module(loaded, settings, ids, key, roots)
    out = out.push(module)
  end

  ok(out)
end

# The file `key` of `loaded` with its names rewritten. `ids` is the number of node ids of the parser, which the
# receivers of rewritten constant members count from. A query (`settings.unused` false) is lenient about an
# unused import only in a root, the file the editor is changing; every file it imports keeps the rule, so what a query
# accepts of them is what `check` accepts, and the check cache may hold them.
def rewrite_module(
  loaded: Modules.Loaded,
  settings: Env.Settings,
  ids: Int,
  key: String,
  roots: List[String],
) -> Result[LinkedModule]
  module = loaded.modules[key]
  cx = Resolve.Context(
    settings: settings,
    modules: loaded.modules,
    me: module,
    visible: visible_structs(module, loaded.modules),
    ids: ids,
    type_parameters: [],
  )

  declarations = try Rewrite.rewrite_declarations(cx)
  try ImportUse.check(module, loaded.modules, settings.unused or !roots.include?(key))

  ok(
    LinkedModule(
      key: key,
      file: module.file,
      name: module.name,
      prefix: module.prefix,
      first_id: module.first_id,
      next_id: Ast.next_free_id(module.program),
      text: module.text,
      declarations: declarations,
      aliases: module.aliases,
      named: linked_names(module, loaded.modules),
      reexported: reexported_names(module, loaded.modules),
      parsed: module.program,
      watched: module.origin.watched,
      probed: module.origin.probed,
      blank_line_after_end: module.origin.blank_line_after_end,
      max_line_width: module.origin.max_line_width,
      stubbed: module.stubbed,
      styled: module.styled,
      block: module.block,
      package: module.origin.package,
      tested: module.tested,
      host: module.host,
      imports: module.imports,
      native_files: NativeLibrary.files(module.origin.natives),
    ),
  )
end

# Each local name of the import lists of `module` and the linked name it stands for.
def linked_names(module: Modules.Module, modules: Map[String, Modules.Module]) -> Map[String, String]
  out: Map[String, String] = {}
  for local in module.named.keys
    entry = module.named[local]
    out = out.put(local, Modules.linked_name(modules, modules[entry.target], entry.name))
  end

  out
end

# Each name the file re-exports and the linked name of the declaration it stands for.
def reexported_names(module: Modules.Module, modules: Map[String, Modules.Module]) -> Map[String, String]
  out: Map[String, String] = {}
  for name in module.reexports.keys
    out = out.put(name, Modules.linked_name(modules, module, name))
  end

  out
end

# A file may update its own structs and the exported structs of the files it imports (the privacy rule of `.with`, the
# `visible` predicate as data). A file imported by name counts as imported, with all its exported
# structs: an alias import of it would allow them too.
def visible_structs(module: Modules.Module, modules: Map[String, Modules.Module]) -> List[String]
  names = structs_of(modules, module, module.names)
  for target in module.aliases.values
    names = names.concat(structs_of(modules, modules[target], modules[target].public))
  end

  for entry in module.named.values
    names = names.concat(structs_of(modules, modules[entry.target], modules[entry.target].public))
    # A module block sees the private structs of its file too.
    if Declarations.struct?(Modules.kind_in(modules[entry.target], entry.name))
      names = names.push(Modules.linked_name(modules, modules[entry.target], entry.name))
    end
  end

  Set.new(names).to_a.sort
end

# The linked names of the structs among `kinds`, which are names of `module` (a re-exported struct is the original's).
def structs_of(
  modules: Map[String, Modules.Module],
  module: Modules.Module,
  kinds: Map[String, Declarations.Kind],
) -> List[String]
  structs = kinds.keys.filter do |name| Declarations.struct?(kinds[name]) end
  structs.map do |name| Modules.linked_name(modules, module, name) end
end

# Like `link_file`, with the trees of `parses` for the files whose text is the same (Modules.load_with).
def link_file_with(path: String, settings: Env.Settings, parses: Modules.Parses) -> Linking
  loaded = Modules.load_with(path, settings, parses)
  return link_loaded(loaded.unwrap!, settings) if loaded.ok?

  Linking.Failed(Failure.unpack_failure(loaded.message))
end
