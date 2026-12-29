## What a check takes from the cache of checked modules (modules/check_cache.agc) and what it enters there, for the
## check of one file (front.agc) and of several at once (check_group.agc).

import Checker from "../check/checker"
import Style from "../check/check_style"
import CheckCache from "../modules/check_cache"
import Env from "../modules/link_env"
import Modules from "../modules/modules"
import TypeCode from "../modules/type_code"
import T from "../syntax/types"

## The modules of a walk that are clean, and the types of their constants by linked name (Checker.check_query_taking).
struct Clean
  keys: Set[String]
  constants: Map[String, T.Type]
end

## The clean modules of `loaded`.
def clean_of(loaded: Modules.Loaded) -> Clean
  keys: List[String] = []
  constants: Map[String, T.Type] = {}
  for key in loaded.order
    module = loaded.modules[key]
    if module.clean
      keys = keys.push(key)
      for name in module.constants.keys
        constants = constants.put(name, module.constants[name])
      end
    end
  end

  Clean(keys: Set.new(keys), constants: constants)
end

## The keys of the modules of the walk whose text follows the style rule blank_line_after_end: those whose entry says
## so, and those of a project that asks for the rule which are looked at now. Not their files: a root keeps the name it
## was given, which a link and a `..` can make that of another file.
def styled_modules(loaded: Modules.Loaded) -> Set[String]
  keys: List[String] = []
  for key in loaded.order
    module = loaded.modules[key]
    if module.styled or (module.origin.blank_line_after_end and Style.follows_rule?(module.file, module.text))
      keys = keys.push(key)
    end
  end

  Set.new(keys)
end

## Whether some stub of the walk is not vouched for: its module is parsed from a stub but its bodies are not known to
## be fine for this tree.
def unvouched?(loaded: Modules.Loaded) -> Bool
  loaded.modules.values.any? do |module: Modules.Module| module.stubbed and !module.clean end
end

## Whether `file` is one that the walk parsed from a stub: a problem there could come from the stub, so it is not
## given.
def stand_in?(loaded: Modules.Loaded, file: String) -> Bool
  (
    loaded.stubs > 0 and
    loaded.modules.values.any? do |module: Modules.Module| module.stubbed and module.file == file end
  )
end

## Enters in the cache the modules of a program that was checked: those of `entered`, whose bodies passed, with the
## tree that vouches for them, and the roots `passed`, whose whole program has no problem, with their digest. Any other
## module that such a root reaches gets an entry that says what its text imports, for the proof of the root
## (check_proof.agc). A module that is clean has its entry already, and one with no digest gets none.
def enter(
  entered: List[String],
  passed: List[String],
  loaded: Modules.Loaded,
  checked: Checker.Checked,
  settings: Env.Settings,
  styled: Set[String],
) -> Void
  keys: Map[String, String] = {}
  for key in loaded.order
    keys = keys.put(loaded.modules[key].prefix, key)
  end

  cache = settings.workspace.check_cache
  sound = Set.new(entered)
  for key in reached(passed, loaded).union(sound).to_a
    module = loaded.modules[key]
    next if module.digest == "" or (module.clean and !passed.include?(key))

    held = CheckCache.find(cache, key, module.digest)
    entry = held.unwrap_or(first_entry(module))
    entry = entry.with(styled: entry.styled or styled.include?(key))
    if passed.include?(key)
      entry = entry.with(root: CheckCache.root_digest(settings.test_file, module.tree))
    end

    # The tree of a test file may have a `main` that the file as an import has not.
    if sound.include?(key) and !module.clean and !module.tested
      entry = vouching(entry, module, checked, keys)
    end

    if held.none? or held.unwrap! != entry
      CheckCache.store(cache, key, module.digest, entry)
    end
  end
end

## Enters what the texts of the files `keys` say, which no check vouches for, so the next look at the files that import
## one (check_proof.agc) can tell whether it still shows them the same.
def note(keys: List[String], loaded: Modules.Loaded, settings: Env.Settings) -> Void
  cache = settings.workspace.check_cache
  for key in keys
    module = loaded.modules[key]
    next if module.digest == "" or module.tested or CheckCache.find(cache, key, module.digest).some?

    CheckCache.store(cache, key, module.digest, first_entry(module))
  end
end

private

# `roots` and every module that they import, at any depth.
def reached(roots: List[String], loaded: Modules.Loaded) -> Set[String]
  found = Set.new(roots)
  work = roots
  while !work.empty?
    below = work.flat_map do |key: String| loaded.modules[key].imports end
    work = below.uniq.select do |key: String| !found.include?(key) end
    found = found.union(Set.new(work))
  end

  found
end

# The entry of a text that no check vouches for.
def first_entry(module: Modules.Module) -> CheckCache.Entry
  CheckCache.Entry(
    tree: "",
    root: "",
    interface: module.shown,
    styled: false,
    stub: "",
    imports: Modules.import_files(module.key, module.program),
    constants: {},
  )
end

# `entry` with the tree digest of `module`, its stub and the types of its constants. Without the types of all its
# constants a module is never clean, and needs no stub.
def vouching(
  entry: CheckCache.Entry,
  module: Modules.Module,
  checked: Checker.Checked,
  keys: Map[String, String],
) -> CheckCache.Entry
  constants = coded_constants(module, checked, keys)
  return entry.with(tree: module.tree, stub: "", constants: {}) if !constants.ok?

  stub = CheckCache.stub_of(module.text, module.program, whole_names_of(checked, module.prefix))
  entry.with(tree: module.tree, stub: stub.unwrap_or(""), constants: constants.unwrap!)
end

# The names that the module with `prefix` declares its templates and its needy generic functions with, which its stub
# keeps whole: a check of an importer reads the needs of a generic function from its body (Checker.json_needs).
def whole_names_of(checked: Checker.Checked, prefix: String) -> Set[String]
  names = checked.templates.concat(checked.needy).filter do |name: String| name.start_with?(prefix) end
  Set.new(names.map do |name: String| name.slice(prefix.length, name.length - prefix.length) end)
end

# The type of each constant of `module` that `checked` recorded, as type_code.agc writes it, by the name the module
# declares it with.
def coded_constants(
  module: Modules.Module,
  checked: Checker.Checked,
  keys: Map[String, String],
) -> Result[Map[String, String]]
  found: Map[String, String] = {}
  for name in CheckCache.constant_names(module.program)
    linked = module.prefix + name
    return error("the check recorded no type for #{linked}") if !checked.constant_types.has_key?(linked)

    found = found.put(name, try TypeCode.encode(checked.constant_types[linked], keys))
  end

  ok(found)
end
