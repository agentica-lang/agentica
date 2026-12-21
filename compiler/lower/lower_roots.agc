## What the file of one root holds, for a program that several roots share (Ir.Root): the functions, the constants and
## the sources the root has when it is compiled alone. The tables of the shared program (types, constants, spans) are
## those of all the roots, so only the numbers in the file differ from the ones of a compile alone. A program shows no
## such number, except in the keys of JSON.schema, in the names of a profile and in the name of a regex constant.

import Defaults from "../check/defaults"
import Linker from "../modules/linker"
import Ast from "../syntax/ast"
import Source from "../syntax/source"
import Ir from "ir"

## The root whose modules are `reach`, itself first, with the constants `kept` in their initialization order. by_name
## has the index of each declared function. `none` when the root does not fit: it calls JSON.schema, which writes the
## linked names of the types, it has two instances of a template whose names print alike, or its start could read a
## constant that it does not build (`set_before_read?`).
def root_of(
  program: Ir.Program,
  reach: List[Linker.LinkedModule],
  kept: List[Ast.ConstDecl],
  by_name: Map[String, Int],
  written: Map[String, String],
) -> Optional[Ir.Root]
  file = source_index(program, reach[0].file)
  span = reach[0].parsed.span
  main = by_name["#{reach[0].prefix}main"]
  start: Optional[Ir.Function] = none
  entry = main
  globals = 0
  functions = reached_functions(program, declared(reach, by_name))
  if functions.to_a.any? do |index: Int| program.functions[index].body.any?(&global?) end
    built = start_of(program, kept, main, file, span)
    return none if !set_before_read?(program, built)

    start = some(built)
    entry = program.entry
    globals = program.globals
    functions = functions.union(reached_functions(program, named(built)))
  end

  return none if functions.to_a.any? do |index: Int| program.functions[index].body.any?(&schema?) end

  names = plain_names(program, functions, reach[0].prefix)
  return none if names.none?

  sources = Set.new(functions.to_a.map do |index: Int| program.functions[index].file end)
  for module in reach
    if module.declarations.any?(&defaulted?)
      sources = sources.add(source_index(program, module.file))
    end
  end

  other = Ir.Function(
    name: "<function of another root>",
    params: 0,
    captures: 0,
    slots: 1,
    body: trap(file, span),
    file: file,
    span: span,
  )

  some(
    Ir.Root(
      key: reach[0].key,
      span: span,
      file: file,
      functions: functions,
      sources: sources,
      entry: entry,
      globals: globals,
      start: start,
      other: other,
      names: names.unwrap!,
      written: written,
    ),
  )
end

private

def source_index(program: Ir.Program, file: String) -> Int
  program.sources.find_index { |source: Ir.SourceFile| source.file == file }.unwrap!
end

def declared(reach: List[Linker.LinkedModule], by_name: Map[String, Int]) -> List[Int]
  found: List[Int] = []
  for module in reach
    for decl in module.declarations
      case decl
        Ast.Decl.Function(node) if by_name.has_key?(node.name) -> found = found.push(by_name[node.name])
        _ -> next
      end
    end
  end

  found
end

def defaulted?(decl: Ast.Decl) -> Bool
  case decl
    Ast.Decl.Struct(node) -> node.fields.any? do |field: Ast.FieldDecl| Defaults.field_default?(field) end
    _ -> false
  end
end

# The names that are not the same alone: those of the root file, without the prefix that only a shared program
# gives it,
# and those of the instances that got a number (`row[Pair]#2`, comptime_templates.agc) because another root has one of
# the same name, without it; `none` when the root itself has both.
def plain_names(program: Ir.Program, functions: Set[Int], prefix: String) -> Optional[Map[Int, String]]
  names: Map[Int, String] = {}
  bases: Set[String] = Set.new([])
  for index in functions.to_a
    linked = program.functions[index].name
    parts = linked.split("]#")
    name = linked
    if parts.size > 1
      name = "#{parts[0]}]"
    end

    return none if name.end_with?("]") and bases.include?(name)

    bases = bases.add(name)
    if name.start_with?(prefix)
      name = name.slice(prefix.length, name.length - prefix.length)
    end

    if name != linked
      names = names.put(index, name)
    end
  end

  some(names)
end

def global?(instr: Ir.Instr) -> Bool = instr.op == "global"

def schema?(instr: Ir.Instr) -> Bool = instr.op == "call-builtin" and instr.name == "JSON.schema"

# The `<start>` of the program with the calls of `kept` alone, in that order, and the main of the root.
def start_of(program: Ir.Program, kept: List[Ast.ConstDecl], main: Int, file: Int, span: Source.Span) -> Ir.Function
  shared = program.functions[program.entry]
  calls: Map[String, Int] = {}
  at = 0
  for instr in shared.body
    if instr.op == "global-set"
      calls = calls.put(program.global_names[instr.args[1]], at - 1)
    end

    at += 1
  end

  body = [Ir.instr("step", [], file, [span])]
  for decl in kept
    body = body.push(shared.body[calls[decl.name]]).push(shared.body[calls[decl.name] + 1])
  end

  body = body.push(Ir.instr("tail-call", [0, main], file, [span]))
  shared.with(body: body.concat(nothing(file, span).drop(1)), file: file, span: span)
end

# Whether every function that `start` runs reads only the slots that `start` set before the call. What a root builds is
# planned from scans of the whole group, so this is the one check that no constant of another root's code is missing.
def set_before_read?(program: Ir.Program, start: Ir.Function) -> Bool
  slots: Set[Int] = Set.new([])
  seen: Set[Int] = Set.new([])
  for instr in start.body
    if instr.op == "global-set"
      slots = slots.add(instr.args[1])
    else
      # A function seen before a slot was set reads none that is unset later.
      fresh = newly_reached(program, seen, callees([instr]))
      seen = seen.union(Set.new(fresh))
      unset = fresh.any? do |index: Int|
        program.functions[index].body.any? { |read: Ir.Instr| global?(read) and !slots.include?(read.args[1]) }
      end

      return false if unset
    end
  end

  true
end

# A body that ends the run with RUNTIME-INTERNAL, as nothing may call it: `not` takes no Void.
def trap(file: Int, span: Source.Span) -> List[Ir.Instr]
  body = nothing(file, span)
  body.take(2).push(Ir.instr("not", [0, 0], file, [span])).push(body[2])
end

# A body that gives Void: a function starts with a step and ends with a return.
def nothing(file: Int, span: Source.Span) -> List[Ir.Instr]
  [
    Ir.instr("step", [], file, [span]),
    Ir.Instr(op: "const", args: [0], imm: Ir.Imm.Void, name: "", file: file, spans: [span]),
    Ir.instr("return", [0], file, [span]),
  ]
end

# The functions `from` and those that they name, with the blocks inside, to a fixed point.
def reached_functions(program: Ir.Program, from: List[Int]) -> Set[Int]
  Set.new(newly_reached(program, Set.new([]), from))
end

# The functions `from` and those that they name, to a fixed point, without the ones in `seen` and past them.
def newly_reached(program: Ir.Program, seen: Set[Int], from: List[Int]) -> List[Int]
  pending = from.select do |index: Int| !seen.include?(index) end
  found = seen.union(Set.new(pending))
  at = 0
  while at < pending.size
    for index in named(program.functions[pending[at]])
      if !found.include?(index)
        found = found.add(index)
        pending = pending.push(index)
      end
    end

    at += 1
  end

  pending
end

def named(function: Ir.Function) -> List[Int] = callees(function.body)

def callees(body: List[Ir.Instr]) -> List[Int]
  found: List[Int] = []
  for instr in body
    if instr.op == "call" or instr.op == "tail-call" or instr.op == "closure"
      found = found.push(instr.args[1])
    end
  end

  found
end
