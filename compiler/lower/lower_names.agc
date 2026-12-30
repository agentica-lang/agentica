## The names of a lowered module that no other module changes. A linked name starts with the place of its module in the
## program (`@3::User`), which an import added anywhere can move, and a regex constant has a node id of the whole
## program. A stable name has the key of the module instead (`KEY::User`), and a regex constant its id inside the
## module. The path of a file is a name too, as a root has the path that was typed: its stable name is the key. The
## lowering writes stable names, and the join (lower_join.agc) reads them back.

import Linker from "../modules/linker"
import Ast from "../syntax/ast"
import {PRELUDE_PREFIX} from "../syntax/prelude_name"
import Types from "../syntax/types"
import Scans from "lower_scan"

## The stable name of each linked name that the program declares ("Enum.Variant" for a variant) and of the path of each
## file, and the reverse. A builtin name is in neither.
struct Names
  stable: Map[String, String]
  linked: Map[String, String]
end

## The names that the modules declare. `templates` are linked names too: no module declares them any more
## (comptime_templates.agc), but functions still call them.
def of(modules: List[Linker.LinkedModule], templates: List[String]) -> Names
  names = Names(stable: {}, linked: {})
  keys: Map[String, String] = {}
  for module in modules
    keys = keys.put(module.prefix, module.key)
    names = paired(names, module.file, Linker.home_key(module))
    for decl in module.declarations
      case decl
        Ast.Decl.Function(node) -> names = with_name(names, module, node.name)
        Ast.Decl.Constant(node) -> names = with_name(names, module, node.name)
        Ast.Decl.Struct(node) -> names = with_name(names, module, node.name)
        Ast.Decl.TypeAlias(node) -> names = with_name(names, module, node.name)
        Ast.Decl.Enum(node) ->
          names = with_name(names, module, node.name)
          for variant in node.variants
            names = with_name(names, module, "#{node.name}.#{variant.name}")
          end

        _ -> next
      end
    end
  end

  for name in templates
    prefix = Linker.prefix_of(name)
    names = paired(names, name, "#{keys[prefix]}::#{Types.display_name(name)}")
  end

  names
end

## The names with the constant of a regex literal of the module.
def with_regex(names: Names, module: Linker.LinkedModule, regex: Ast.RegexLit) -> Names
  id = regex.id
  # The copies that the checker makes have ids past those of the files.
  if id >= module.first_id and id < module.next_id
    id -= module.first_id
  end

  paired(names, Scans.regex_constant(regex), "#{module.key}::#{Scans.regex_name(id)}")
end

## The names with the functions and the regex constants of a module that an earlier compile kept, by their stable
## names: the stub of the module may lack them. The linked name of a regex constant is its stable one: a stub has other
## ids.
def with_names(names: Names, module: Linker.LinkedModule, stable: List[String]) -> Names
  found = names
  start = module.key.length + 2
  for name in stable
    own = name.slice(start, name.length - start)
    linked = module.prefix + own
    if own.include?("#")
      linked = name
    end

    found = paired(found, linked, name)
  end

  found
end

## The type of a JSON target with each name in it as `names` maps it.
def renamed(type: Types.Type, names: Map[String, String]) -> Types.Type
  case type
    Types.Type.List(item) -> Types.Type.List(renamed(item, names))
    Types.Type.Optional(item) -> Types.Type.Optional(renamed(item, names))
    Types.Type.Map(key, value) -> Types.Type.Map(key, renamed(value, names))
    Types.Type.Struct(name, args) -> Types.Type.Struct(names.get(name, name), renamed_all(args, names))
    Types.Type.Enum(name, args) -> Types.Type.Enum(names.get(name, name), renamed_all(args, names))
    _ -> type
  end
end

## Whether the text has a name that only one program gives: a linked name (`@3::User`) or that of a regex constant with
## its id in the program. A text of the user that looks like one counts too.
def of_program?(text: String) -> Bool
  start = Scans.REGEX_START
  return true if text.start_with?(start) and text.slice(start.length, text.length - start.length).to_i.ok?
  return false if !text.include?("@")

  text.split("@").drop(1).any? do |rest: String|
    stop = rest.index_of("::").unwrap_or(0)
    stop > 0 and rest.slice(0, stop).to_i.ok?
  end
end

private

def renamed_all(types: List[Types.Type], names: Map[String, String]) -> List[Types.Type]
  types.map do |type: Types.Type| renamed(type, names) end
end

def with_name(names: Names, module: Linker.LinkedModule, name: String) -> Names
  # A function of the prelude has a name that no program changes.
  return paired(names, name, name) if module.file.start_with?(PRELUDE_PREFIX)

  size = module.prefix.length
  paired(names, name, "#{module.key}::#{name.slice(size, name.length - size)}")
end

def paired(names: Names, linked: String, stable: String) -> Names
  Names(stable: names.stable.put(linked, stable), linked: names.linked.put(stable, linked))
end
