## Several files that linked into one program (Linker.link_programs), for the callers that check them together and then
## leave out the files that reach a problem: `agentica check` (check_group.agc) and `agentica test`
## (bdd/bdd_group.agc).

import Linker from "../modules/linker"

## The program, the keys of the modules that each root reaches, and the modules by key.
struct Group
  program: Linker.Linked
  reached: Map[String, List[String]]
  modules: Map[String, Linker.LinkedModule]
end

## The group of the roots that linked, or `none` when fewer than `least` did.
def of(programs: Linker.Programs, least: Int = 2) -> Optional[Group]
  return none if programs.linked.none?

  program = programs.linked.unwrap!
  return none if program.roots.size < least

  modules: Map[String, Linker.LinkedModule] = {}
  for module in program.modules
    modules = modules.put(module.key, module)
  end

  some(Group(program: program, reached: programs.reached, modules: modules))
end

## The roots that reach none of `files`.
def without(group: Group, roots: List[String], files: Set[String]) -> List[String]
  roots.select do |root: String|
    !group.reached[root].any? do |key: String| files.include?(group.modules[key].file) end
  end
end

## The program of `roots` alone, its modules in the order that the first root links them, then the next.
def slice(group: Group, roots: List[String]) -> Linker.Linked
  keys = roots.flat_map do |root: String| group.reached[root] end
  group.program.with(
    root: group.modules[roots[0]].parsed,
    modules: keys.uniq.map do |key: String| group.modules[key] end,
    roots: roots,
  )
end
