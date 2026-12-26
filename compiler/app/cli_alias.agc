## The builtins that a name from another language stands for, for `agentica help`: `select` and `List.select` are
## `List.filter` (which `help` writes in its Ruby form, `list.select()`), `len` is `size` or `length` of each type that
## has one, `value!` is `Result.unwrap!`. The names come from the tables the checker already keeps for its "did you
## mean" help (check_tables.agc), plus every public builtin whose method name (the part after the dot) is the name
## asked.

import {ENTRIES, FUNCTION_ALIASES, PUBLIC_NAMES} from "../catalog/builtins"
import CatalogJson from "../catalog/catalog_json"
import RubyForm from "../check/ruby_form"
import Tables from "../check/check_tables"

## The public builtins that `name` stands for, sorted, or an empty list. `name` is a method name (`strip`) or a
## receiver kind and a method name (`String.strip`); with a kind only the builtins of that kind count. It may also be
## the form that `help` prints and suggests, a receiver and a method name (`list.select`, `codec.schema`). A name that
## is itself a public builtin is not asked here.
def targets(name: String) -> List[String]
  parts = name.split(".")
  modules = Tables.method_modules()
  kind = ""
  method = name
  if parts.size == 2 and modules.has_key?(parts[0])
    kind = parts[0]
    method = parts[1]
  elsif parts.size == 2
    return on_receiver(parts[0], parts[1])
  elsif parts.size != 1
    return []
  end

  found = (
    from_aliases(method, kind, Tables.method_aliases())
      .concat(from_aliases(method, kind, FUNCTION_ALIASES))
      .concat(from_renamed(method, kind, modules))
      .concat(from_method_names(method, kind, modules))
  )

  public = found.uniq.sort.filter do |target: String| CatalogJson.public(target).ok? end
  return [] if public.size > MAX_TARGETS

  # The builtins written as a method of that name come first: `join` is the join of a List before `Path.join`.
  written = public.filter do |target: String| RubyForm.written_as?(target, method) end
  written.concat(public.filter do |target: String| !RubyForm.written_as?(target, method) end)
end

## The checker's hints for the methods that a bare `name` is on some type (`List.contains: a List has no ...`), by
## `Kind.name`. A name with a dot has none: its own hint is looked up whole.
def kind_hints(name: String) -> Map[String, String] = ending_with(Tables.foreign_kind_methods(), name, {})

## The kind_hints of `name` and the checker's hints for the functions it names in some module
## (`String.from_int: use n.to_s` for `from_int`), by `Kind.name`.
def name_hints(name: String) -> Map[String, String] = ending_with(Tables.foreign_names(), name, kind_hints(name))

private

# A name that stands for more builtins than this is too vague to list. `to_i` is on Float, String, Time and each
# integer type, so it stays under.
MAX_TARGETS = 12

# The builtins written as `receiver.method()`, where `receiver` is the name that their signature gives the value.
def on_receiver(receiver: String, method: String) -> List[String]
  return [] if method == ""

  PUBLIC_NAMES.sort.select do |name: String|
    parameters = ENTRIES[name].parameters
    parameters.size > 0 and parameters[0].name == receiver and RubyForm.written_as?(name, method)
  end
end

# `found` with each entry of `hints` whose key is `Kind.name`; none for a name with a dot.
def ending_with(hints: Map[String, String], name: String, found: Map[String, String]) -> Map[String, String]
  return found if name.include?(".")

  for key in hints.keys.sort
    if key.end_with?(".#{name}")
      found = found.put(key, hints[key])
    end
  end

  found
end

# The method aliases of the checker: `List.select` is `List.filter`, and the kind of a record has dots of its own
# (`Time.Date.iso8601`). `self` (`String.to_s`) is no builtin.
def from_aliases(method: String, kind: String, aliases: Map[String, String]) -> List[String]
  found: List[String] = []
  for key in aliases.keys.sort
    pieces = key.split(".")
    owner = pieces.take(pieces.size - 1).join(".")
    target = aliases[key]
    if pieces[pieces.size - 1] == method and (kind == "" or owner == kind) and target != "self"
      found = found.push(target)
    end
  end

  found
end

# The foreign method names of the checker: `len` is `size` or `length`, in each module that has one.
def from_renamed(method: String, kind: String, modules: Map[String, String]) -> List[String]
  renamed = Tables.foreign_methods().get(method)
  return [] if renamed.none?

  aliases = Tables.method_aliases()
  found: List[String] = []
  for receiver in modules.keys.sort
    if kind == "" or receiver == kind
      for candidate in renamed.unwrap!
        alias = aliases.get("#{receiver}.#{candidate}")
        if alias.some?
          found = found.push(alias.unwrap!)
        else
          found = found.push("#{modules[receiver]}.#{candidate}")
        end
      end
    end
  end

  found
end

# The builtins whose method name is `method`: `strip` is `String.strip`.
def from_method_names(method: String, kind: String, modules: Map[String, String]) -> List[String]
  ending = ".#{method}"
  found: List[String] = []
  for candidate in PUBLIC_NAMES.sort
    if candidate.end_with?(ending) and (kind == "" or candidate.start_with?("#{modules[kind]}."))
      found = found.push(candidate)
    end
  end

  found
end
