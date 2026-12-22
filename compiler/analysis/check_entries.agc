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

## The files of the walk whose text follows the style rule blank_line_after_end: those whose entry says so, and those
## of a project that asks for the rule which are looked at now.
def styled_files(loaded: Modules.Loaded) -> Set[String]
  files: List[String] = []
  for key in loaded.order
    module = loaded.modules[key]
    if module.styled or (module.origin.blank_line_after_end and Style.follows_rule?(module.file, module.text))
      files = files.push(module.file)
    end
  end

  Set.new(files)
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

## Enters in the cache the modules `entered` of a program that was checked, whose bodies passed. A module that is clean
## has its entry already, and one with no digest gets none.
def enter(
  entered: List[String],
  loaded: Modules.Loaded,
  checked: Checker.Checked,
  settings: Env.Settings,
  styled: Set[String],
) -> Void
  keys: Map[String, String] = {}
  for key in loaded.order
    keys = keys.put(loaded.modules[key].prefix, key)
  end

  for key in entered
    module = loaded.modules[key]
    next if module.digest == "" or module.clean

    stub = ""
    case CheckCache.stub_of(module.text, module.program, whole_names_of(checked, module.prefix))
      some(found) -> stub = found
      none -> stub = stub
    end

    constants = coded_constants(module, checked, keys)
    # Without the types of all its constants a module is never clean, so its stub would not be used either.
    if constants.ok?
      CheckCache.store(
        settings.workspace.check_cache,
        key,
        module.digest,
        CheckCache.Entry(
          tree: module.tree,
          styled: styled.include?(module.file),
          stub: stub,
          constants: constants.unwrap!,
        ),
      )
    end
  end
end

private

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
