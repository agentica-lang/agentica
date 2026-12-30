## The lowering: takes a linked and checked program and gives the VM IR (ir.agc), or the first
## LOWER- problem. The function table is, in this order: the declared functions in program order, the kept constants in
## initialization order, `<start>` when the program has constant slots, then the blocks in the order they were found
## (docs/grammar/06-semantics.md).
##
## Recursion: lowering an expression or a statement takes at most 3 VM frames for each level of the tree (most shapes
## take 1 or 2, because many calls are tail calls), and the checker allows 1,000 levels (CHECK-TOO-DEEP), so it uses
## about 3,000 of the 10,000 frames of the VM. The scans that read the whole tree use a worklist and do not recurse.

import Builtins from "../catalog/builtins"
import {ENUMS} from "../catalog/builtins"
import Constants from "../check/check_const"
import Checker from "../check/checker"
import State from "../check/check_state"
import Defaults from "../check/defaults"
import Diag from "../diagnostics/diagnostic"
import Failure from "../diagnostics/problem"
import Declarations from "../modules/declarations"
import Linker from "../modules/linker"
import Ast from "../syntax/ast"
import Walk from "../syntax/ast_walk"
import {PRELUDE_PREFIX} from "../syntax/prelude_name"
import Source from "../syntax/source"
import Types from "../syntax/types"
import Ir from "ir"
import Const from "lower_const"
import Expr from "lower_expr"
import Join from "lower_join"
import Names from "lower_names"
import Program from "lower_program"
import Roots from "lower_roots"
import Scans from "lower_scan"
import Lowering from "lower_state"
import Native from "lower_native"
import Stmt from "lower_stmt"
import {BUILTIN_STRUCTS, CODEC_BUILTINS, ENUM_NAME, ENUM_PARSE, VM_BUILTINS} from "lower_tables"

## The result of lowering: the program, or the first problem (the file it is in comes with it).
enum Lowered
  Done(Ir.Program)
  Failed(Failure.Problem)
end

## A program that is lowered with the code of some modules from an earlier compile: the program and the parts, in the
## order of its modules and then of the files of the prelude.
struct Kept
  program: Ir.Program
  parts: List[Lowering.Part]
  names: Names.Names
end

## Lowers a linked program that the checker accepted.
def lower(linked: Linker.Linked, checked: Checker.Checked) -> Lowered
  lowered(run(linked, checked, ["main"], false, Set.new([]), Builtins.default_enums()))
end

## Lowers as `lower` does, for a program that goes only to the writer, which does not read Program.functions:
## they are left out.
def lower_for_writer(linked: Linker.Linked, checked: Checker.Checked) -> Lowered
  lowered(run(linked, checked, ["main"], false, Set.new([]), Builtins.default_enums(), false))
end

## Lowers as `lower` does, with the constants that the functions `roots` reach built in place of those of `main`, which
## the program need not have: an entry of a session (compiler/session/). Every struct and enum that JSON.decode can
## build is in the Decodable table, used or not, so the table entry of a type is the same in every entry. The functions
## named in `kept` are not lowered: each stands as a function with its name and no body, for one that the caller
## already holds lowered (an entry keeps the functions it did not change, compiler/session/session_image.agc).
## `defaults` is Builtins.default_enums(), which a session builds once.
def lower_from(
  linked: Linker.Linked,
  checked: Checker.Checked,
  roots: List[String],
  kept: Set[String],
  defaults: Set[String],
) -> Lowered
  lowered(run(linked, checked, roots, true, kept, defaults))
end

## What each module gives to the program (Lowering.Part), in the order of the program, and last the files of the
## prelude.
def parts(linked: Linker.Linked, checked: Checker.Checked) -> Result[List[Lowering.Part]]
  ok((try prepared(linked, checked, ["main"], false, Set.new([]), Builtins.default_enums())).parts)
end

## Lowers as `lower_for_writer` does a program of one or several roots that Checker.check_kept accepted. held has the
## part of each module that is not lowered, by its key: all that is said of its functions, its constants and the types
## that they use comes from there, since the module may be a stub with less.
def lower_kept(linked: Linker.Linked, checked: Checker.Checked, held: Map[String, Lowering.Part]) -> Result[Kept]
  roots = linked.modules.select do |module: Linker.LinkedModule| linked.roots.include?(module.key) end
  mains = roots.map do |module: Linker.LinkedModule| "#{module.prefix}main" end

  found = try prepared(linked, checked, mains, false, Set.new([]), Builtins.default_enums(), held)
  ok(Kept(program: try program_of(linked, checked, found, false, false), parts: found.parts, names: found.names))
end

## The program of `kept`, whose functions have no body, with Program.roots: what the file of each root holds. `facts`
## has what the functions name (Join.described), reaches the modules of each root, itself first, and reads is that of
## Reuse.Lowered. A root that this does not fit is not in Program.roots, and the caller compiles it alone. An error
## when `reads` does not fit a root.
def with_roots(
  kept: Kept,
  facts: Roots.Facts,
  checked: Checker.Checked,
  reaches: List[List[Linker.LinkedModule]],
  reads: Map[String, List[String]],
) -> Result[Ir.Program]
  program = kept.program
  names = kept.names
  by_name = program.linked.unwrap!.numbers.functions
  by_key: Map[String, Lowering.Part] = {}
  for part in kept.parts
    by_key = by_key.put(part.key, by_key.get(part.key, part))
  end

  own: List[Ir.Root] = []
  for reach in reaches
    keys = Set.new(reach.map do |module: Linker.LinkedModule| module.key end)
    reached = reach.map do |module: Linker.LinkedModule| by_key[module.key] end
    main = names.stable["#{reach[0].prefix}main"]
    # A file with a regex literal imports std/regex, so the constants that compile reads are in the order too.
    regexes = regexes_of(kept.parts.select do |part: Lowering.Part| keys.include?(part.key) end)
    ordered = try Constants.order(reach, reads)
    order = ordered.map { |name: String| names.stable[name] }.concat(regexes)
    called = called_in(checked, reach)
    # The functions are those of the whole program: what a root does not call changes nothing.
    own_plan = plan_of(kept.parts, called, names, order, [main])
    declared = reached.flat_map do |part: Lowering.Part|
      part.functions.map { |body: Lowering.Body| by_name[names.linked[body.name]] }
    end

    built = linked_names(own_plan.kept, names)
    case Roots.root_of(program, facts, reach, declared, built, by_name, std_aliases(reach, reached))
      some(root) -> own = own.push(root)
      none -> next
    end
  end

  ok(program.with(roots: own))
end

private

# A function or constant of the program with the file it is declared in.
struct Located
  file: String
  function: Ast.FunctionDecl
end

struct LocatedConst
  file: String
  constant: Ast.ConstDecl
end

struct LocatedStruct
  file: String
  decl: Ast.StructDecl
end

# What one module gives before it is lowered: its part, with no unit and no type that only the checker knows, the names
# with those of its regex constants, those constants, and the covered expressions (Scans.Scan).
struct Scanned
  part: Lowering.Part
  names: Names.Names
  regexes: List[LocatedConst]
  covered: List[Int]
end

# The declarations of the modules of a program, in order.
struct Declared
  modules: List[Linker.LinkedModule]
  all: List[Ast.Decl] = []
  functions: List[Located] = []
  host_functions: Map[String, String] = {}
  constants: List[LocatedConst] = []
  structs: List[LocatedStruct] = []
  struct_decls: Map[String, Ast.StructDecl] = {}
  enum_decls: Map[String, Ast.EnumDecl] = {}
  callbacks: List[Ast.ResourceDecl] = []
end

# What the modules say before they are lowered: their parts, with no unit yet, the names, the constants of the regex
# literals, the ids of the files, and the builtin types that the tables need.
struct Facts
  parts: List[Lowering.Part]
  names: Names.Names
  hoisted: List[LocatedConst]
  ranges: List[Linker.IdRange]
  used: Set[String]
end

# A program with its modules lowered, before the join. constants are the constants to build, by stable name, and
# printed has the name in the program of each regex constant that has another there.
struct Prepared
  parts: List[Lowering.Part]
  names: Names.Names
  plan: Const.Plan
  tables: Program.Tables
  cx: Lowering.Cx
  declared: Declared
  constants: Map[String, Ir.Unit]
  printed: Map[String, String]
end

def prepared(
  linked: Linker.Linked,
  checked: Checker.Checked,
  roots: List[String],
  every_type: Bool,
  kept: Set[String],
  defaults: Set[String],
  held: Map[String, Lowering.Part] = {},
) -> Result[Prepared]
  declared = try declared_in(checked.program.concat(checked.prelude))
  facts = facts_of(linked, checked, declared, defaults, held)
  parts = facts.parts
  names = facts.names
  tables = tables_of(declared, facts, every_type)
  order = checked.constants.map { |name: String| names.stable[name] }.concat(regexes_of(parts))
  mains = roots.map do |name: String| names.stable.get(name, name) end
  plan = plan_of(parts, checked.called, names, order, mains)
  cx = try context(linked, checked, declared, facts, tables)
  units = try function_units(cx, names, declared, kept, held)
  # The functions of a session stay from entry to entry, so there the ids of the nodes themselves keep the names apart,
  # and an entry lowers only the constants that it builds.
  printed: Map[String, String] = {}
  wanted = order
  if every_type
    wanted = plan.kept
  else
    printed = held_regex_names(regex_names(facts.hoisted, facts.ranges), declared.modules, facts.ranges, held)
  end

  constants = declared.constants.concat(facts.hoisted)
  built = try constant_units(cx, names, constants, wanted, Set.new(plan.kept), held_constants(held))

  ok(
    Prepared(
      parts: with_units(parts, units, built),
      names: names,
      plan: plan,
      tables: tables,
      cx: cx,
      declared: declared,
      constants: built,
      printed: printed,
    ),
  )
end

def declared_in(modules: List[Linker.LinkedModule]) -> Result[Declared]
  functions: List[Located] = []
  host_functions: Map[String, String] = {}
  constants: List[LocatedConst] = []
  structs: List[LocatedStruct] = []
  callbacks: List[Ast.ResourceDecl] = []
  decls: List[Ast.Decl] = []
  struct_decls: Map[String, Ast.StructDecl] = {}
  enum_decls: Map[String, Ast.EnumDecl] = {}
  for module in modules
    for decl in module.declarations
      decls = decls.push(decl)
      case decl
        Ast.Decl.Function(node) ->
          case node.host
            some(key) ->
              if VM_BUILTINS.include?(key) or CODEC_BUILTINS.include?(key) or key == ENUM_NAME or key == ENUM_PARSE
                return error(
                  Failure.pack(
                    Failure.problem(
                      module.file,
                      "",
                      "LOWER-UNSUPPORTED",
                      "host module function \"#{key}\" collides with a VM builtin",
                      node.span,
                      Diag.Help.NoHelp,
                    ),
                  ),
                )
              end

              host_functions = host_functions.put(node.name, key)
            none -> functions = functions.push(Located(file: module.file, function: node))
          end

        Ast.Decl.Constant(node) -> constants = constants.push(LocatedConst(file: module.file, constant: node))
        Ast.Decl.Struct(node) ->
          structs = structs.push(LocatedStruct(file: module.file, decl: node))
          struct_decls = struct_decls.put(node.name, node)
        Ast.Decl.Enum(node) -> enum_decls = enum_decls.put(node.name, node)
        Ast.Decl.Resource(node) ->
          if node.callback.some?
            callbacks = callbacks.push(node)
          end

        _ -> functions = functions
      end
    end
  end

  ok(
    Declared(
      modules: modules,
      all: decls,
      functions: functions,
      host_functions: host_functions,
      constants: constants,
      structs: structs,
      struct_decls: struct_decls,
      enum_decls: enum_decls,
      callbacks: callbacks,
    ),
  )
end

def facts_of(
  linked: Linker.Linked,
  checked: Checker.Checked,
  declared: Declared,
  defaults: Set[String],
  held: Map[String, Lowering.Part],
) -> Facts
  watched = Set.new(BUILTIN_STRUCTS.concat(ENUMS.keys).push("Optional"))
  derived = derived_calls(checked, declared.functions)
  names = Names.of(declared.modules, checked.templates)
  parts: List[Lowering.Part] = []
  covered: Set[Int] = Set.new([])
  hoisted: List[LocatedConst] = []
  sizes: Map[Int, Int] = {}
  for module in declared.modules
    part = held.get(module.key)
    if part.some?
      names = Names.with_names(names, module, names_of(part.unwrap!))
      parts = parts.push(part.unwrap!)
      sizes = sizes.put(module.first_id, part.unwrap!.ids)
      next
    end

    scanned = scan_module(checked, module, names, watched, derived)
    names = scanned.names
    covered = covered.union(Set.new(scanned.covered))
    hoisted = hoisted.concat(scanned.regexes)
    parts = parts.push(scanned.part)
  end

  ranges = Linker.id_ranges(linked, checked.types.size, sizes)
  mentioned = mentioned_in(checked.types, ranges, linked.files.size, covered, watched)
  parts = with_checked(linked, checked, parts, ranges, mentioned, held)
  # The last ones are those of the copies and the prelude, which belong to no file.
  used = defaults.union(mentioned[linked.files.size])
  for part in parts
    used = used.union(Set.new(part.used))
  end

  Facts(parts: parts, names: names, hoisted: hoisted, ranges: ranges, used: with_implied(used))
end

# The builtin types used, and those that the VM builds with no expression that names them.
def with_implied(found: Set[String]) -> Set[String]
  used = found
  # Any builtin, and error(...), may hand back an Error, which the VM builds only when the table has the record and
  # Optional (agc_error_struct, vm/builtins.c); without them every error payload stays a String.
  used = used.add("Error").add("Optional")
  if used.include?("TaskDown")
    # The VM builds the reason of a TaskDown, so the enum is in the table even when no expression names it.
    used = used.add("TaskExit")
  end

  none_records = Builtins.none_default_records()
  if used.to_a.any? do |name: String| none_records.include?(name) end
    # A record whose left-out field defaults to `none` builds an Optional that no expression names.
    used = used.add("Optional")
  end

  used
end

def tables_of(declared: Declared, facts: Facts, every_type: Bool) -> Program.Tables
  names = facts.names
  type_names = facts.parts.flat_map do |part: Lowering.Part| linked_names(part.type_names, names) end
  if every_type
    type_names = type_names.concat(declared.all.flat_map(&type_declared))
  end

  targets = facts.parts.flat_map do |part: Lowering.Part| part.targets end
  targets = targets.concat(facts.parts.flat_map do |part: Lowering.Part| part.constant_targets end)
  targets = targets.map do |type: Types.Type| Names.renamed(type, names.linked) end
  Program.build(declared.all, facts.used, type_names, targets)
end

def context(
  linked: Linker.Linked,
  checked: Checker.Checked,
  declared: Declared,
  facts: Facts,
  tables: Program.Tables,
) -> Result[Lowering.Cx]
  by_name: Map[String, Int] = {}
  for part in facts.parts
    for body in part.functions
      by_name = by_name.put(facts.names.linked[body.name], by_name.size)
    end
  end

  values: Map[String, Ast.Expr] = {}
  for entry in declared.constants.concat(facts.hoisted)
    values = values.put(entry.constant.name, entry.constant.value)
  end

  cx = Lowering.Cx(
    types: checked.types,
    resolved: checked.resolved,
    user_types: tables.user_types,
    structs: tables.infos,
    enums: tables.enum_index,
    variants: tables.variants,
    json_types: tables.json_types,
    layouts: {},
    functions: by_name,
    bodies: checked.bodies,
    instance_at: checked.instance_at,
    step_tries: checked.step_tries,
    flat_safe: checked.flat_safe,
    slots: checked.slots,
    fills: fills_of(declared.functions, values),
    field_fills: field_fills_of(declared.structs, values),
    reads: reads_of(facts.parts, facts.names),
    file: linked.modules[0].file,
    expression: &Expr.lower_expression,
    block: &Stmt.lower_block_function,
    case_value: &Stmt.lower_case_value,
    build_value: &Stmt.lower_build,
    built: checked.built,
  )

  layouts: Map[String, String] = {}
  for entry in declared.structs
    if entry.decl.layout != ""
      layout = try Native.struct_layout(cx, entry.decl.name, declared.struct_decls)
      layouts = layouts.put(entry.decl.name, layout)
    end
  end

  for callback in declared.callbacks
    layouts = layouts.put(callback.name, Native.callback_signature(callback))
  end

  ok(cx.with(layouts: layouts, host_functions: declared.host_functions))
end

# The units of the functions, in order, but for those of the modules of `held`. One named in `kept` is not lowered: it
# stands with its name and no body.
def function_units(
  cx: Lowering.Cx,
  names: Names.Names,
  declared: Declared,
  kept: Set[String],
  held: Map[String, Lowering.Part],
) -> Result[List[Ir.Unit]]
  units: List[Ir.Unit] = []
  for entry in declared.functions
    next if held.has_key?(names.stable[entry.file])

    made = try function_unit(cx, names, declared, entry, kept)
    if entry.file.start_with?(PRELUDE_PREFIX)
      made = pin_prelude_spans(made)
    end

    units = units.push(made)
  end

  ok(units)
end

def function_unit(
  cx: Lowering.Cx,
  names: Names.Names,
  declared: Declared,
  entry: Located,
  kept: Set[String],
) -> Result[Ir.Unit]
  function = entry.function
  name = names.stable[function.name]
  params = function.params.map do |param: Ast.Param| param.name end
  if kept.include?(function.name)
    held = Ir.Function(name: name, params: params.size, captures: 0, slots: 0, body: [], file: 0, span: function.span)

    return ok(alone(Ir.Named(function: held, files: [names.stable[entry.file]])))
  end

  case function.native
    some(native) ->
      here = cx.with(file: entry.file)
      ok(alone(try Native.lower(here, names.stable, function, native, declared.struct_decls, declared.enum_decls)))
    none -> unit(cx, names.stable, entry.file, name, params, function.body, function.span)
  end
end

def held_constants(held: Map[String, Lowering.Part]) -> Map[String, Ir.Unit]
  units: Map[String, Ir.Unit] = {}
  for part in held.values
    for constant in part.constants.concat(part.regexes)
      if constant.unit.some?
        units = units.put(constant.body.name, constant.unit.unwrap!)
      end
    end
  end

  units
end

# The units of the constants `wanted` that are no literal, by their stable names. One that is not in `built` may not
# lower, and that is no error: it has no unit. Those of `held` have theirs.
def constant_units(
  cx: Lowering.Cx,
  names: Names.Names,
  constants: List[LocatedConst],
  wanted: List[String],
  built: Set[String],
  held: Map[String, Ir.Unit],
) -> Result[Map[String, Ir.Unit]]
  located: Map[String, LocatedConst] = {}
  for entry in constants
    located = located.put(names.stable[entry.constant.name], entry)
  end

  units = held
  for name in wanted
    next if units.has_key?(name)

    constant = located[name].constant
    case cx.reads[constant.name]
      Lowering.Read.Literal(_) -> next
      Lowering.Read.Slot ->
        body = [Ast.Stmt.Return(Ast.Return(id: constant.id, value: some(constant.value), span: constant.span))]
        lowered = unit(cx, names.stable, located[name].file, name, [], body, constant.span)
        if lowered.ok?
          units = units.put(name, lowered.unwrap!)
        elsif built.include?(name)
          return error(lowered.message)
        end
    end
  end

  ok(units)
end

def run(
  linked: Linker.Linked,
  checked: Checker.Checked,
  roots: List[String],
  every_type: Bool,
  kept: Set[String],
  defaults: Set[String],
  joined: Bool = true,
) -> Result[Ir.Program]
  program_of(linked, checked, try prepared(linked, checked, roots, every_type, kept, defaults), every_type, joined)
end

def program_of(
  linked: Linker.Linked,
  checked: Checker.Checked,
  found: Prepared,
  every_type: Bool,
  joined: Bool,
) -> Result[Ir.Program]
  names = found.names
  plan = found.plan
  tables = found.tables
  by_name = found.cx.functions
  # What the join builds: the functions of each part, then the constants.
  units = found.parts.flat_map do |part: Lowering.Part| part.units end
  declared = units.size
  built = plan.kept.map do |name: String| found.constants[name] end
  units = units.concat(built)
  files = source_order(linked, found, built)
  index_of: Map[String, Int] = {}
  for file in files
    index_of = index_of.put(names.stable[file], index_of.size)
  end

  structs: Map[String, Int] = {}
  for name in tables.infos.keys
    structs = structs.put(name, tables.infos[name].index)
  end

  numbers = Ir.Numbers(
    functions: by_name,
    structs: structs,
    variants: tables.variants,
    slots: plan.slots,
    files: index_of,
    names: printed_names(found),
  )

  start = plan.slots.size > 0
  entry = by_name.get("main", 0)
  starts: List[Ir.Function] = []
  if start
    starts = [start_function(linked.root.span, plan, built, index_of, declared, entry)]
    entry = units.size
  end

  sources = found.declared.modules.map do |module: Linker.LinkedModule| source_of(module) end
  kept_sources = used_sources(sources, files)
  functions: List[Ir.Function] = []
  if joined
    functions = try Join.functions(units, starts, numbers, every_type)
  end

  program = Ir.Program(
    sources: kept_sources,
    structs: with_defaults(found.cx, tables.structs, tables.instances),
    enums: tables.enums,
    instances: tables.instances,
    written: std_aliases(linked.modules, found.parts),
    functions: functions,
    entry: entry,
    globals: plan.slots.size,
    global_names: linked_names(slot_names(plan), names),
    span: linked.root.span,
  )

  return ok(program) if joined

  ok(program.with(linked: some(Ir.Linked(codes: codes_of(found, names, built), starts: starts, numbers: numbers))))
end

# The instances of each template that a function of the modules `reach` reaches: a call of a template calls those when
# the modules are compiled alone, not the ones of another root.
def called_in(checked: Checker.Checked, reach: List[Linker.LinkedModule]) -> Map[String, List[String]]
  prefixes = Set.new(reach.map do |module: Linker.LinkedModule| module.prefix end)
  called: Map[String, List[String]] = {}
  for template in checked.called.keys
    own = checked.called[template].select do |instance: String|
      checked.reaches[instance].roots.any? do |name: String| prefixes.include?(Linker.prefix_of(name)) end
    end

    called = called.put(template, own)
  end

  called
end

# The plan of the constants. order is the initialization order of the declared ones and the regex literals, and called
# the instances that a call of each template stands for, by linked name. The names in order and roots are stable.
def plan_of(
  parts: List[Lowering.Part],
  called: Map[String, List[String]],
  names: Names.Names,
  order: List[String],
  roots: List[String],
) -> Const.Plan
  functions = parts.flat_map do |part: Lowering.Part| part.functions end
  if called.size > 0
    instances: Map[String, List[String]] = {}
    for template in called.keys
      instances = instances.put(
        names.stable[template],
        called[template].map do |name: String| names.stable.get(name, name) end,
      )
    end

    functions = functions.map do |body: Lowering.Body|
      body.with(calls: body.calls.flat_map do |name: String| instances.get(name, [name]) end)
    end
  end

  constants = parts.flat_map do |part: Lowering.Part| part.constants.concat(part.regexes) end
  Const.plan(functions, constants, order, roots)
end

# The stable names of the constants of the regex literals, which come after every declared constant.
def regexes_of(parts: List[Lowering.Part]) -> List[String]
  parts.flat_map do |part: Lowering.Part| part.regexes.map { |constant: Lowering.Constant| constant.body.name } end
end

def linked_names(stable: List[String], names: Names.Names) -> List[String]
  stable.map do |name: String| names.linked.get(name, name) end
end

# The parts with what was lowered: the units of all the functions in order, and those of the constants by name.
def with_units(
  parts: List[Lowering.Part],
  units: List[Ir.Unit],
  constants: Map[String, Ir.Unit],
) -> List[Lowering.Part]
  at = 0
  filled: List[Lowering.Part] = []
  for part in parts
    if !part.units.empty?
      filled = filled.push(part)
      next
    end

    size = part.functions.size
    filled = filled.push(
      part.with(
        units: units.drop(at).take(size),
        constants: with_initializers(part.constants, constants),
        regexes: with_initializers(part.regexes, constants),
      ),
    )

    at += size
  end

  filled
end

def with_initializers(constants: List[Lowering.Constant], units: Map[String, Ir.Unit]) -> List[Lowering.Constant]
  constants.map do |constant: Lowering.Constant| constant.with(unit: units.get(constant.body.name)) end
end

# The linked name of each stable name, but for a constant the name that its function has in the program.
def printed_names(found: Prepared) -> Map[String, String]
  names = found.names.linked
  for name in found.plan.kept
    linked = names[name]
    names = names.put(name, found.printed.get(linked, linked))
  end

  names
end

# The linked name of the constant of each slot, in slot order.
def slot_names(plan: Const.Plan) -> List[String]
  names = List.repeat("", plan.slots.size)
  for name in plan.slots.keys
    names = names.set(plan.slots[name], name)
  end

  names
end

# The structs that JSON.decode may build, alone or as an instance, get the defaults of their fields.
def with_defaults(cx: Lowering.Cx, structs: List[Ir.StructDef], instances: List[Ir.InstanceDef]) -> List[Ir.StructDef]
  generic = Set.new(instances.map do |instance: Ir.InstanceDef| instance.struct_name end)
  found: List[Ir.StructDef] = []
  for entry in structs
    fill = cx.field_fills.get(entry.name)
    if fill.some? and (entry.decodable or generic.include?(entry.name))
      values = fill.unwrap!.values
      defaults: List[Ir.FieldDefault] = []
      for field in entry.fields
        value = values.get(field)
        default = Ir.FieldDefault.Required
        if value.some?
          default = field_default(cx, value.unwrap!)
        end

        defaults = defaults.push(default)
      end

      found = found.push(entry.with(defaults: defaults))
    else
      found = found.push(entry)
    end
  end

  found
end

# The default a missing key gives. A none or a JSON.Field variant is Required: a missing key already gives it.
def field_default(cx: Lowering.Cx, value: Ast.Expr) -> Ir.FieldDefault
  case value
    Ast.Expr.Literal(node) -> literal_default(node.value, false, Types.uint64?(cx.types[node.id]), cx.types[node.id])
    Ast.Expr.Unary(node) ->
      case node.operand
        Ast.Expr.Literal(operand) ->
          literal_default(operand.value, true, Types.uint64?(cx.types[node.id]), cx.types[operand.id])
        _ -> Ir.FieldDefault.Required
      end

    Ast.Expr.ListLit(_) -> Ir.FieldDefault.EmptyList
    Ast.Expr.MapLit(_) -> Ir.FieldDefault.EmptyMap
    Ast.Expr.EnumConstructor(node) ->
      id = cx.variants.get("#{node.enum_name}.#{node.variant_name}")
      return Ir.FieldDefault.Required if node.enum_name == "JSON.Field" or id.none?

      Ir.FieldDefault.Variant(id.unwrap!)
    _ -> Ir.FieldDefault.Required
  end
end

def literal_default(value: Ast.LitValue, negative: Bool, uint64: Bool, type: Types.Type) -> Ir.FieldDefault
  case value
    Ast.LitValue.Whole(number) ->
      return Ir.FieldDefault.Value(Ir.Imm.UInt64(0)) if uint64 and negative
      return Ir.FieldDefault.Value(Ir.Imm.UInt64(number)) if uint64
      return Ir.FieldDefault.Value(Ir.Imm.Int(-number)) if negative

      Ir.FieldDefault.Value(Ir.Imm.Int(number))
    Ast.LitValue.Huge(digits) ->
      return Ir.FieldDefault.Value(Ir.Imm.UInt64(Types.uint64_bits(digits))) if uint64 and !negative

      Ir.FieldDefault.Value(Ir.Imm.Int(-9_223_372_036_854_775_807 - 1))
    Ast.LitValue.Real(number, text) ->
      return Ir.FieldDefault.Value(Ir.real(-number, "-#{text}", type)) if negative

      Ir.FieldDefault.Value(Ir.real(number, text, type))
    Ast.LitValue.Text(text) -> Ir.FieldDefault.Value(Ir.Imm.Text(text))
    Ast.LitValue.Flag(flag) -> Ir.FieldDefault.Value(Ir.Imm.Bool(flag))
    Ast.LitValue.Nothing -> Ir.FieldDefault.Required
  end
end

# A file of the prelude is only a name in the program: no text, so no program can show its lines.
def source_of(module: Linker.LinkedModule) -> Ir.SourceFile
  return Ir.SourceFile(file: module.file, name: module.name, text: "") if module.file.start_with?(PRELUDE_PREFIX)

  Ir.SourceFile(file: module.file, name: module.name, text: module.text)
end

# The code of each module, then that of each constant to build.
def codes_of(found: Prepared, names: Names.Names, built: List[Ir.Unit]) -> List[Ir.Code]
  codes: List[Ir.Code] = []
  for at in 0...found.parts.size
    next if found.parts[at].units.empty?

    file = names.stable[found.declared.modules[at].file]
    codes = codes.push(Ir.Code(file: file, constant: false, units: found.parts[at].units))
  end

  codes.concat(built.map { |unit: Ir.Unit| Ir.Code(file: unit.function.files[0], constant: true, units: [unit]) })
end

# Every span in a function of the prelude becomes the first character of its file: the file has no text, and the VM
# reports a runtime error of a prelude function at the call of the program (docs/vm/03-ir-and-bytecode.md). The
# number of spans of each instruction stays, because the loader checks it. Only the units of functions are pinned: the
# prelude has no constants and no regex literals, so no unit of `constant_units` is of one of its files.
def pin_prelude_spans(unit: Ir.Unit) -> Ir.Unit
  start = Source.Position(offset: 0, line: 1, column: 1)
  pinned = Source.Span(start: start, stop: start)
  blocks: Map[Int, Ir.Named] = {}
  for at in unit.blocks.keys
    blocks = blocks.put(at, pin_named(unit.blocks[at], pinned))
  end

  Ir.Unit(function: pin_named(unit.function, pinned), blocks: blocks)
end

def pin_named(named: Ir.Named, pinned: Source.Span) -> Ir.Named
  body = named.function.body.map do |instr: Ir.Instr| pin_instr(instr, pinned) end
  named.with(function: named.function.with(body: body, span: pinned))
end

def pin_instr(instr: Ir.Instr, pinned: Source.Span) -> Ir.Instr
  instr.with(spans: instr.spans.map do |_span: Source.Span| pinned end)
end

# The functions that have default values, by name, with the file each is declared in. A default that names a constant
# is the value of the constant, written at the place of the name (Const.in_place).
def fills_of(functions: List[Located], values: Map[String, Ast.Expr]) -> Map[String, Lowering.Fill]
  fills: Map[String, Lowering.Fill] = {}
  for entry in functions
    shape = Defaults.shape(entry.function.params)
    if Defaults.has_defaults?(shape)
      params = entry.function.params.map do |param: Ast.Param|
        param.with(default: param.default.map do |value: Ast.Expr| Const.in_place(value, values) end)
      end

      fill = Lowering.Fill(shape: shape, params: params, file: entry.file)
      fills = fills.put(entry.function.name, fill)
    end
  end

  fills
end

# The structs that have fields with a default value, by name, with the file each is declared in.
def field_fills_of(structs: List[LocatedStruct], constants: Map[String, Ast.Expr]) -> Map[String, Lowering.FieldFill]
  fills: Map[String, Lowering.FieldFill] = {}
  for entry in structs
    values: Map[String, Ast.Expr] = {}
    for field in entry.decl.fields
      case field.default
        some(value) -> values = values.put(field.name, Const.in_place(value, constants))
        none -> values = values
      end
    end

    if values.size > 0
      fill = Lowering.FieldFill(values: values, file: entry.file)
      fills = fills.put(entry.decl.name, fill)
    end
  end

  fills
end

# A function that makes no block.
def alone(function: Ir.Named) -> Ir.Unit = Ir.Unit(function: function, blocks: {})

# Lowers one function, and the blocks in it.
def unit(
  cx: Lowering.Cx,
  names: Map[String, String],
  file: String,
  name: String,
  params: List[String],
  body: List[Ast.Stmt],
  span: Source.Span,
) -> Result[Ir.Unit]
  here = cx.with(file: file)
  inner = Lowering.fresh(names, file, {}, 0)
  done = try Stmt.lower_function(here, inner, name, params, [], body, span, false)
  ok(Ir.Unit(function: done.function, blocks: done.fx.blocks))
end

# The functions of the program that a method call or a field access calls, by its id: a derived method (`u.to_yaml`,
# State.Resolved.Call) or a derivation of the type (`User.row_schema`, State.Resolved.TypeCall). No Call node names
# them, so without these the constants that their bodies read would not be kept (lower_const.agc). The call of a
# template names the instance it calls.
def derived_calls(checked: Checker.Checked, functions: List[Located]) -> Map[Int, String]
  names = Set.new(functions.map do |entry: Located| entry.function.name end)
  out: Map[Int, String] = {}
  for id in checked.resolved.keys
    case checked.resolved[id]
      State.Resolved.Call(name, _) if names.include?(name) or checked.called.has_key?(name) ->
        out = out.put(id, checked.instance_at.get(id, name))
      State.Resolved.TypeCall(name, _) -> out = out.put(id, checked.instance_at.get(id, name))
      _ -> next
    end
  end

  out
end

# What a module says before it is lowered.
def scan_module(
  checked: Checker.Checked,
  module: Linker.LinkedModule,
  before: Names.Names,
  watched: Set[String],
  derived: Map[Int, String],
) -> Scanned
  names = before
  functions: List[Lowering.Body] = []
  constants: List[Lowering.Constant] = []
  regexes: List[Lowering.Constant] = []
  hoisted: List[LocatedConst] = []
  scans: List[Scans.Scan] = []
  written: List[String] = []
  targets: List[Types.Type] = []
  constant_targets: List[Types.Type] = []
  for decl in module.declarations
    case decl
      Ast.Decl.Function(node) ->
        next if node.host.some?

        scan = Scans.scan_body(node.body, watched, derived)
        written = written.concat(Scans.written_signature(node, watched))
        targets = targets.concat(json_targets(checked.types, scan.type_ids))
        scans = scans.push(scan)
        for regex in scan.regexes
          names = Names.with_regex(names, module, regex)
          inner = Scans.scan_value(regex.call, watched)
          scans = scans.push(inner.with(type_names: []))
          constant = regex_constant(regex)
          regexes = regexes.push(Lowering.Constant(body: body_of(constant.name, inner, names), literal: none))
          hoisted = hoisted.push(LocatedConst(file: module.file, constant: constant))
        end

        functions = functions.push(body_of(node.name, scan, names))
      Ast.Decl.Constant(node) ->
        scan = Scans.scan_value(node.value, watched)
        case node.type
          some(ref) -> written = written.concat(Scans.written_in(ref, watched))
          none -> written = written
        end

        constant_targets = constant_targets.concat(json_targets(checked.types, scan.type_ids))
        scans = scans.push(scan)
        literal = Const.literal_value(checked.types, node.value)
        # In the order of the text, which decides the order of the initialization (Constants.check_all).
        read = Walk.references(node.value).map do |found: Ast.ConstRef| found.name end
        body = body_of(node.name, scan.with(consts: read), names)
        constants = constants.push(Lowering.Constant(body: body, literal: literal))
      _ -> written = written.concat(declared_names(decl, watched))
    end
  end

  for scan in scans
    written = written.concat(scan.written)
  end

  called = Set.new(scans.flat_map do |scan: Scans.Scan| scan.calls end).to_a
  used = written.concat(called.flat_map(&Builtins.default_records))
  part = Lowering.Part(
    key: module.key,
    ids: module.next_id - module.first_id,
    functions: functions,
    constants: constants,
    regexes: regexes,
    used: used,
    type_names: scans.flat_map { |scan: Scans.Scan| scan.type_names }.map { |name| names.stable.get(name, name) },
    targets: targets.map do |type: Types.Type| Names.renamed(type, names.stable) end,
    constant_targets: constant_targets.map do |type: Types.Type| Names.renamed(type, names.stable) end,
    aliases: aliases_of(module),
  )

  covered = scans.flat_map do |scan: Scans.Scan| scan.covered end
  Scanned(part: part, names: names, regexes: hoisted, covered: covered)
end

def body_of(name: String, scan: Scans.Scan, names: Names.Names) -> Lowering.Body
  calls: List[String] = []
  for call in scan.calls
    found = names.stable.get(call)
    if found.some?
      calls = calls.push(found.unwrap!)
    elsif Names.of_program?(call)
      # No declaration gave it: the entry of the module refuses it (module_entry.agc).
      calls = calls.push(call)
    end
  end

  reads = scan.consts.map do |read: String| names.stable.get(read, read) end
  Lowering.Body(name: names.stable[name], reads: reads, calls: calls)
end

# A regex literal in a function body becomes a constant of the file of the function, so the pattern is compiled once
# however often the body runs. Its value is the call of the literal, and it comes after every constant of the program,
# those of std/regex among them. The constant takes the id and span of the literal.
def regex_constant(regex: Ast.RegexLit) -> Ast.ConstDecl
  Ast.ConstDecl(
    id: regex.id,
    name: Scans.regex_constant(regex),
    name_span: regex.span,
    type: none,
    value: regex.call,
    exported: false,
    doc: none,
    span: regex.span,
  )
end

# The parts of the files with what the checker found: the types that the expressions of the file mention, and the
# prelude functions that its calls run. A module block has its ids in its file. The modules of a group of test files
# are fewer than the files and in another order, so the ids tell which file a module is.
def with_checked(
  linked: Linker.Linked,
  checked: Checker.Checked,
  parts: List[Lowering.Part],
  ranges: List[Linker.IdRange],
  mentioned: List[Set[String]],
  held: Map[String, Lowering.Part],
) -> List[Lowering.Part]
  prelude = prelude_calls(checked.bodies, ranges, linked.files.size)
  file_at: Map[Int, Int] = {}
  for file in 0...linked.files.size
    if linked.files[file].next > linked.files[file].first
      file_at = file_at.put(linked.files[file].first, file)
    end
  end

  out = parts
  for at in 0...linked.modules.size
    module = linked.modules[at]
    next if module.block != "" or module.next_id == module.first_id or held.has_key?(module.key)

    file = file_at[module.first_id]
    used = Set.new(out[at].used).union(mentioned[file]).to_a
    out = out.set(at, out[at].with(used: used, prelude: prelude[file]))
  end

  out
end

# The prelude functions that the calls of each file run, each once.
def prelude_calls(bodies: Map[Int, String], ranges: List[Linker.IdRange], files: Int) -> List[List[String]]
  found: List[List[String]] = List.repeat([], files)
  sorted = Linker.by_first(ranges)
  for id in bodies.keys
    file = Linker.file_of(sorted, id)
    if file >= 0 and !found[file].include?(bodies[id])
      found = found.set(file, found[file].push(bodies[id]))
    end
  end

  found
end

# The name in the program of each hoisted regex constant whose name there is another: with the id that the literal has
# when every file is parsed anew, so the bytes do not tell which trees the compile was given.
def regex_names(hoisted: List[LocatedConst], ranges: List[Linker.IdRange]) -> Map[String, String]
  names: Map[String, String] = {}
  sorted = Linker.by_first(ranges)
  for entry in hoisted
    at = Linker.range_at(sorted, entry.constant.id)
    next if at < 0 or sorted[at].first == sorted[at].place

    id = sorted[at].place + entry.constant.id - sorted[at].first
    names = names.put(entry.constant.name, Scans.regex_name(id))
  end

  names
end

# `printed` with the name in the program of each regex constant of the parts of `held`, whose stable name ends in its
# id in the file.
def held_regex_names(
  printed: Map[String, String],
  modules: List[Linker.LinkedModule],
  ranges: List[Linker.IdRange],
  held: Map[String, Lowering.Part],
) -> Map[String, String]
  names = printed
  places: Map[Int, Int] = {}
  for range in ranges
    places = places.put(range.first, range.place)
  end

  for module in modules
    for regex in held.get(module.key).to_a.flat_map { |part: Lowering.Part| part.regexes }
      id = regex.body.name.split("#").last.to_i!
      names = names.put(regex.body.name, Scans.regex_name(places[module.first_id] + id))
    end
  end

  names
end

# The names of the functions of a part and of its regex constants.
def names_of(part: Lowering.Part) -> List[String]
  part.functions
    .concat(part.regexes.map do |constant: Lowering.Constant| constant.body end)
    .map do |body| body.name end
end

# The watched type names the field types of a struct and the payload types of an enum write.
def declared_names(decl: Ast.Decl, watched: Set[String]) -> List[String]
  found: List[String] = []
  case decl
    Ast.Decl.Struct(node) ->
      for field in node.fields
        found = found.concat(Scans.written_in(field.type, watched))
      end

    Ast.Decl.Enum(node) ->
      for variant in node.variants
        for ref in variant.payload_types
          found = found.concat(Scans.written_in(ref, watched))
        end
      end

    _ -> found = found
  end

  found
end

# The types the checker recorded at the type names used as a value: those of the JSON targets, an alias resolved and a
# List or Map whole (check_json_type), and the struct or enum of a Type.codec. A name with no type recorded
# (Type.members) is left out.
def json_targets(types: List[Types.Type], ids: List[Int]) -> List[Types.Type]
  found: List[Types.Type] = []
  for id in ids
    if id < types.size and !Types.unknown?(types[id])
      case types[id]
        Types.Type.Codec(item) -> found = found.push(item)
        _ -> found = found.push(types[id])
      end
    end
  end

  found
end

# The watched struct and enum names that the types of the expressions of each file mention, and last those of the
# copies that the checker made. The type of a covered expression is not walked below its top: the rest has the names of
# its child's type, walked at the child's id. Nested some(...), ok(...) or [...] hold one another's types, so walking
# each of them whole is quadratic in the depth.
def mentioned_in(
  types: List[Types.Type],
  ranges: List[Linker.IdRange],
  files: Int,
  covered: Set[Int],
  watched: Set[String],
) -> List[Set[String]]
  sets: List[Set[String]] = List.repeat(Set.new([]), files + 1)
  for range in ranges
    at = range.file
    if at < 0
      at = files
    end

    found = sets[at]
    for id in range.first...range.next
      if covered.include?(id)
        found = top_names(types[id], watched, found)
      else
        found = names_in(types[id], watched, found)
      end
    end

    sets = sets.set(at, found)
  end

  sets
end

# found with the watched name of the top of the type of a covered expression added (a type of another shape, which the
# checker does not give one, is walked whole).
def top_names(type: Types.Type, watched: Set[String], found: Set[String]) -> Set[String]
  case type
    Types.Type.Optional(_) -> only("Optional", watched, found)
    Types.Type.List(_) -> found
    Types.Type.Result(_) -> found
    _ -> names_in(type, watched, found)
  end
end

# found with the watched names in type added. A walk into a type adds to one set: the types of nested expressions
# (some(some(...)), [[...]]) hold one another, so a list made at each level grows with the depth.
def names_in(type: Types.Type, watched: Set[String], found: Set[String]) -> Set[String]
  case type
    Types.Type.Struct(name, args) -> names_in_all(args, watched, only(name, watched, found))
    Types.Type.Enum(name, args) -> names_in_all(args, watched, only(name, watched, found))
    Types.Type.List(item) -> names_in(item, watched, found)
    Types.Type.Set(item) -> names_in(item, watched, found)
    Types.Type.Result(item) -> names_in(item, watched, found)
    Types.Type.Optional(item) -> names_in(item, watched, only("Optional", watched, found))
    Types.Type.Task(item) -> names_in(item, watched, found)
    Types.Type.Channel(item) -> names_in(item, watched, found)
    Types.Type.Address(item) -> names_in(item, watched, found)
    Types.Type.Lazy(item) -> names_in(item, watched, found)
    Types.Type.Codec(item) -> names_in(item, watched, only("Codec.Info", watched, found))
    Types.Type.Map(key, value) -> names_in(value, watched, names_in(key, watched, found))
    Types.Type.ATS(key, value) -> names_in(value, watched, names_in(key, watched, found))
    Types.Type.Fn(params, result) -> names_in(result, watched, names_in_all(params, watched, found))
    _ -> found
  end
end

def names_in_all(types: List[Types.Type], watched: Set[String], found: Set[String]) -> Set[String]
  for type in types
    found = names_in(type, watched, found)
  end

  found
end

def only(name: String, watched: Set[String], found: Set[String]) -> Set[String]
  return found.add(name) if watched.include?(name) and !found.include?(name)

  found
end

# What a read of each constant becomes: the literal of a scalar constant, else its slot.
def reads_of(parts: List[Lowering.Part], names: Names.Names) -> Map[String, Lowering.Read]
  reads: Map[String, Lowering.Read] = {}
  for part in parts
    for constant in part.constants.concat(part.regexes)
      read = constant.literal.map(->(value: Ir.Imm) { Lowering.Read.Literal(value) }).unwrap_or(Lowering.Read.Slot)
      reads = reads.put(names.linked[constant.body.name], read)
    end
  end

  reads
end

# The first alias that a file of the project imports each std/ module with (`import HTTP from "std/http"`), by the key
# of the module. The files of std/ and of packages do not count, so a std/ type that the project only imports by name
# (`import {Download}`) keeps its bare name.
def aliases_of(module: Linker.LinkedModule) -> Map[String, String]
  found: Map[String, String] = {}
  return found if module.key.start_with?("std/") or module.package != ""

  for decl in Declarations.imports_of(module.parsed.declarations)
    alias = decl.alias.unwrap_or("")
    key = module.aliases.get(alias, "")
    if key.start_with?("std/") and !found.has_key?(key)
      found = found.put(key, alias)
    end
  end

  found
end

# The alias of each std/ module that the parts import with one, by the linker prefix of the module. The root file comes
# first, then the other files in link order, and the first alias wins.
def std_aliases(modules: List[Linker.LinkedModule], parts: List[Lowering.Part]) -> Map[String, String]
  prefixes: Map[String, String] = {}
  for module in modules
    if module.key.start_with?("std/") and module.prefix != ""
      prefixes = prefixes.put(module.key, module.prefix)
    end
  end

  written: Map[String, String] = {}
  for part in parts
    for key in part.aliases.keys
      prefix = prefixes.get(key, "")
      if prefix != "" and !written.has_key?(prefix)
        written = written.put(prefix, part.aliases[key])
      end
    end
  end

  written
end

# The files in the order the lowering first emits an instruction of each: the root, then the file of each function,
# then of each kept constant, then of each struct with a field default (a construction lowers the default in the file
# of its struct, which may have no function).
def source_order(linked: Linker.Linked, found: Prepared, kept: List[Ir.Unit]) -> List[String]
  seen: Set[String] = Set.new([linked.modules[0].file])
  files: List[String] = [linked.modules[0].file]
  for at in 0...found.parts.size
    file = found.declared.modules[at].file
    if !found.parts[at].functions.empty? and !seen.include?(file)
      seen = seen.add(file)
      files = files.push(file)
    end
  end

  for unit in kept
    file = found.names.linked[unit.function.files[0]]
    if !seen.include?(file)
      seen = seen.add(file)
      files = files.push(file)
    end
  end

  for entry in found.declared.structs
    defaulted = entry.decl.fields.any? do |field: Ast.FieldDecl| Defaults.field_default?(field) end
    if !seen.include?(entry.file) and defaulted
      seen = seen.add(entry.file)
      files = files.push(entry.file)
    end
  end

  files
end

# The source files in the order of files.
def used_sources(sources: List[Ir.SourceFile], files: List[String]) -> List[Ir.SourceFile]
  by_file: Map[String, Ir.SourceFile] = {}
  for source in sources
    by_file = by_file.put(source.file, source)
  end

  files.map do |file: String| by_file[file] end
end

# `<start>`: a step, then for each kept constant a call of its function and a store of the result in its slot, then a
# tail call of main. The loader wants a function to start with a step and to end with a return, so a `const` and a
# `return` follow the tail call.
def start_function(
  span: Source.Span,
  plan: Const.Plan,
  kept: List[Ir.Unit],
  index_of: Map[String, Int],
  declared: Int,
  main_index: Int,
) -> Ir.Function
  body: List[Ir.Instr] = [Ir.instr("step", [], 0, [span])]
  offset = 0
  for unit in kept
    file = index_of[unit.function.files[0]]
    spans = [unit.function.function.span]
    body = body.push(Ir.instr("call", [0, declared + offset], file, spans))
    body = body.push(Ir.instr("global-set", [0, plan.slots[plan.kept[offset]]], file, spans))
    offset += 1
  end

  body = body.push(Ir.instr("tail-call", [0, main_index], 0, [span]))
  body = body.push(Ir.Instr(op: "const", args: [0], imm: Ir.Imm.Void, name: "", file: 0, spans: [span]))
  body = body.push(Ir.instr("return", [0], 0, [span]))
  Ir.Function(name: "<start>", params: 0, captures: 0, slots: 1, body: body, file: 0, span: span)
end

def lowered(result: Result[Ir.Program]) -> Lowered
  return Lowered.Done(result.unwrap!) if result.ok?

  Lowered.Failed(Failure.unpack(result.message))
end

# The name of a struct or an enum that a declaration makes.
def type_declared(decl: Ast.Decl) -> List[String]
  case decl
    Ast.Decl.Struct(node) -> [node.name]
    Ast.Decl.Enum(node) -> [node.name]
    _ -> []
  end
end
