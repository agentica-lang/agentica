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
import {PRELUDE_PREFIX} from "../syntax/prelude_name"
import Source from "../syntax/source"
import Types from "../syntax/types"
import Ir from "ir"
import Const from "lower_const"
import Expr from "lower_expr"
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

## Lowers a linked program that the checker accepted.
def lower(linked: Linker.Linked, checked: Checker.Checked) -> Lowered
  lowered(run(linked, checked, ["main"], false, Set.new([]), Builtins.default_enums(), []))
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
  lowered(run(linked, checked, roots, true, kept, defaults, []))
end

## Lowers a program that `Linker.link_programs` made from several roots, once for all: Program.roots has what the file
## of each root holds. reached maps the key of a root to those of its modules (Linker.Programs). A root that this does
## not fit is not in Program.roots, and the caller compiles it alone.
def lower_roots(linked: Linker.Linked, checked: Checker.Checked, reached: Map[String, List[String]]) -> Lowered
  modules: Map[String, Linker.LinkedModule] = {}
  for module in linked.modules
    modules = modules.put(module.key, module)
  end

  reaches = linked.roots.map do |root: String| reached[root].map do |key: String| modules[key] end end
  mains = reaches.map do |reach: List[Linker.LinkedModule]| "#{reach[0].prefix}main" end
  lowered(run(linked, checked, mains, false, Set.new([]), Builtins.default_enums(), reaches))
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

# The functions lowered so far, with the block functions their bodies made and the next free index of the table.
struct Table
  functions: List[Ir.Function]
  blocks: Map[Int, Ir.Function]
  block_count: Int
end

# What the scans of all the bodies give: one per function and constant, the watched type names written anywhere, with
# the type names that functions use as a value and the ids of their nodes, and the ids of the covered expressions
# (Scans.Scan). templated has the calls of each function that calls a template, by its index, with the
# template in place of its instances.
struct Scanned
  function_scans: List[Scans.Scan]
  templated: Map[Int, List[String]]
  constant_scans: List[Scans.Scan]
  written: List[String]
  type_names: List[String]
  type_ids: List[Int]
  covered: Set[Int]
end

def run(
  linked: Linker.Linked,
  checked: Checker.Checked,
  roots: List[String],
  every_type: Bool,
  kept: Set[String],
  defaults: Set[String],
  reaches: List[List[Linker.LinkedModule]],
) -> Result[Ir.Program]
  functions: List[Located] = []
  host_functions: Map[String, String] = {}
  constants: List[LocatedConst] = []
  structs: List[LocatedStruct] = []
  callbacks: List[Ast.ResourceDecl] = []
  decls: List[Ast.Decl] = []
  modules = checked.program.concat(checked.prelude)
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
        Ast.Decl.Struct(node) -> structs = structs.push(LocatedStruct(file: module.file, decl: node))
        Ast.Decl.Resource(node) ->
          if node.callback.some?
            callbacks = callbacks.push(node)
          end

        _ -> functions = functions
      end
    end
  end

  function_decls = functions.map do |entry: Located| entry.function end
  constant_decls = constants.map do |entry: LocatedConst| entry.constant end
  watched = Set.new(BUILTIN_STRUCTS.concat(ENUMS.keys).push("Optional"))
  derived = derived_calls(checked, function_decls)
  scanned = scan_all(decls, function_decls, constant_decls, watched, checked.called, derived)
  hoisted = hoisted_regexes(functions, scanned.function_scans)
  constants = constants.concat(hoisted)
  constant_decls = constants.map do |entry: LocatedConst| entry.constant end
  scanned = with_hoisted(scanned, hoisted, watched)
  order = checked.constants.concat(hoisted.map do |entry: LocatedConst| entry.constant.name end)
  ranges = Linker.id_ranges(linked, checked.types.size)
  mentioned = mentioned_in(checked.types, ranges, scanned.covered, watched)
  used = Set.new(scanned.written.concat(mentioned).concat(defaults.to_a))
  used = used.union(called_records(scanned.function_scans.concat(scanned.constant_scans)))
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

  type_names = scanned.type_names
  if every_type
    type_names = type_names.concat(decls.flat_map(&type_declared))
  end

  tables = Program.build(decls, used, type_names, json_targets(checked.types, scanned.type_ids))
  plan = Const.plan(
    function_decls,
    scanned.function_scans,
    constant_decls,
    scanned.constant_scans,
    order,
    roots,
    checked.types,
  )

  start = plan.slots.size > 0
  files_of = constant_files(constants)
  files = source_order(linked, functions, plan.kept, files_of, structs)
  index_of: Map[String, Int] = {}
  for file in files
    index_of = index_of.put(file, index_of.size)
  end

  by_name: Map[String, Int] = {}
  at = 0
  for entry in functions
    by_name = by_name.put(entry.function.name, at)
    at += 1
  end

  main_index = by_name.get("main", 0)
  struct_decls: Map[String, Ast.StructDecl] = {}
  for entry in structs
    struct_decls = struct_decls.put(entry.decl.name, entry.decl)
  end

  enum_decls: Map[String, Ast.EnumDecl] = {}
  for decl in decls
    case decl
      Ast.Decl.Enum(node) -> enum_decls = enum_decls.put(node.name, node)
      _ -> next
    end
  end

  values: Map[String, Ast.Expr] = {}
  for entry in constants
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
    typed_json: every_type,
    layouts: {},
    functions: by_name,
    bodies: checked.bodies,
    instance_at: checked.instance_at,
    step_tries: checked.step_tries,
    flat_safe: checked.flat_safe,
    slots: checked.slots,
    fills: fills_of(functions, index_of, values),
    field_fills: field_fills_of(structs, index_of, values),
    reads: reads_of(plan),
    file: linked.modules[0].file,
    index: 0,
    expression: &Expr.lower_expression,
    block: &Stmt.lower_block_function,
    case_value: &Stmt.lower_case_value,
    build_value: &Stmt.lower_build,
    built: checked.built,
  )

  table_size = functions.size + plan.kept.size
  if start
    table_size += 1
  end

  table = Table(functions: [], blocks: {}, block_count: table_size)
  layouts: Map[String, String] = {}
  for entry in structs
    if entry.decl.layout != ""
      layout = try Native.struct_layout(cx, entry.decl.name, struct_decls)
      layouts = layouts.put(entry.decl.name, layout)
    end
  end

  for callback in callbacks
    layouts = layouts.put(callback.name, Native.callback_signature(callback))
  end

  cx = cx.with(layouts: layouts, host_functions: host_functions)

  for entry in functions
    params = entry.function.params.map do |param: Ast.Param| param.name end
    function = entry.function
    if kept.include?(function.name)
      held = Ir.Function(
        name: function.name,
        params: params.size,
        captures: 0,
        slots: 0,
        body: [],
        file: index_of[entry.file],
        span: function.span,
      )

      table = table.with(functions: table.functions.push(held))
      next
    end

    case function.native
      some(native) ->
        here = cx.with(file: entry.file)
        lowered = try Native.lower(here, function, native, struct_decls, enum_decls, index_of[entry.file])
        table = table.with(functions: table.functions.push(lowered))
      none ->
        table = try add_function(
          cx,
          table,
          entry.file,
          index_of[entry.file],
          function.name,
          params,
          function.body,
          function.span,
        )
    end
  end

  # The functions of a session stay from entry to entry, so there the ids of the nodes themselves keep the names apart.
  names: Map[String, String] = {}
  if !every_type
    names = regex_names(hoisted, ranges)
  end

  for entry in plan.kept
    file = files_of[entry.name]
    name = names.get(entry.name, entry.name)
    body = [Ast.Stmt.Return(Ast.Return(id: entry.id, value: some(entry.value), span: entry.span))]
    table = try add_function(cx, table, file, index_of[file], name, [], body, entry.span)
  end

  built = table.functions
  blocks = table.blocks
  block_count = table.block_count
  if start
    built = built.push(start_function(linked.root.span, plan, files_of, index_of, functions.size, main_index))
  end

  index = table_size
  while index < block_count
    built = built.push(blocks[index])
    index += 1
  end

  entry = main_index
  if start
    entry = functions.size + plan.kept.size
  end

  sources = modules.map do |module: Linker.LinkedModule| source_of(module) end
  kept_sources = used_sources(sources, files)
  program = Ir.Program(
    sources: kept_sources,
    structs: with_defaults(cx, tables.structs, tables.instances),
    enums: tables.enums,
    instances: tables.instances,
    written: std_aliases(linked),
    functions: pin_prelude_spans(built, kept_sources),
    entry: entry,
    globals: plan.slots.size,
    global_names: slot_names(plan),
    span: linked.root.span,
  )

  return ok(program) if reaches.empty?

  facts = Roots.facts_of(program)
  own: List[Ir.Root] = []
  for reach in reaches
    # A file with a regex literal imports std/regex, so the constants that compile reads are in the order too.
    own_files = Set.new(reach.map do |module: Linker.LinkedModule| module.file end)
    own_regexes = hoisted.select do |found: LocatedConst| own_files.include?(found.file) end
    own_order = Constants.order(reach).concat(own_regexes.map do |found: LocatedConst| found.constant.name end)
    main = "#{reach[0].prefix}main"
    own_plan = Const.plan(
      function_decls,
      own_scans(scanned, checked, reach),
      constant_decls,
      scanned.constant_scans,
      own_order,
      [main],
      checked.types,
    )

    found = Roots.root_of(program, facts, reach, own_plan.kept, by_name, std_aliases(linked.with(modules: reach)))
    case found
      some(root) -> own = own.push(root)
      none -> next
    end
  end

  ok(program.with(roots: own))
end

# The scans of the functions as they are when the modules of a root are compiled alone: a call of a template calls the
# instances that a function of those modules reaches, not those of another root.
def own_scans(scanned: Scanned, checked: Checker.Checked, reach: List[Linker.LinkedModule]) -> List[Scans.Scan]
  prefixes = Set.new(reach.map do |module: Linker.LinkedModule| module.prefix end)
  called: Map[String, List[String]] = {}
  for template in checked.called.keys
    own = checked.called[template].select do |instance: String|
      checked.reaches[instance].roots.any? do |name: String| prefixes.include?(Linker.prefix_of(name)) end
    end

    called = called.put(template, own)
  end

  scans = scanned.function_scans
  for at in scanned.templated.keys
    calls = scanned.templated[at].flat_map do |name: String| called.get(name, [name]) end
    scans = scans.set(at, scans[at].with(calls: calls))
  end

  scans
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

# Every span in a function of the prelude becomes the first character of its file: the file has no text, and the VM
# reports a runtime error of a prelude function at the call of the program (docs/vm/03-ir-and-bytecode.md). The
# number of spans of each instruction stays, because the loader checks it.
def pin_prelude_spans(functions: List[Ir.Function], sources: List[Ir.SourceFile]) -> List[Ir.Function]
  start = Source.Position(offset: 0, line: 1, column: 1)
  pinned = Source.Span(start: start, stop: start)
  found: List[Ir.Function] = []
  for function in functions
    if sources[function.file].file.start_with?(PRELUDE_PREFIX)
      body = function.body.map do |instr: Ir.Instr| pin_instr(instr, pinned) end
      found = found.push(function.with(body: body, span: pinned))
    else
      found = found.push(function)
    end
  end

  found
end

def pin_instr(instr: Ir.Instr, pinned: Source.Span) -> Ir.Instr
  instr.with(spans: instr.spans.map do |_span: Source.Span| pinned end)
end

# The functions that have default values, by name, with the file each is declared in. A default that names a constant
# is the value of the constant, written at the place of the name (Const.in_place).
def fills_of(
  functions: List[Located],
  index_of: Map[String, Int],
  values: Map[String, Ast.Expr],
) -> Map[String, Lowering.Fill]
  fills: Map[String, Lowering.Fill] = {}
  for entry in functions
    shape = Defaults.shape(entry.function.params)
    if Defaults.has_defaults?(shape)
      params = entry.function.params.map do |param: Ast.Param|
        param.with(default: param.default.map do |value: Ast.Expr| Const.in_place(value, values) end)
      end

      fill = Lowering.Fill(shape: shape, params: params, file: entry.file, index: index_of[entry.file])
      fills = fills.put(entry.function.name, fill)
    end
  end

  fills
end

# The structs that have fields with a default value, by name, with the file each is declared in.
def field_fills_of(
  structs: List[LocatedStruct],
  index_of: Map[String, Int],
  constants: Map[String, Ast.Expr],
) -> Map[String, Lowering.FieldFill]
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
      fill = Lowering.FieldFill(values: values, file: entry.file, index: index_of[entry.file])
      fills = fills.put(entry.decl.name, fill)
    end
  end

  fills
end

# Lowers one function into a new table whose index is the next to fill, and adds the blocks it made.
def add_function(
  cx: Lowering.Cx,
  table: Table,
  file: String,
  index: Int,
  name: String,
  params: List[String],
  body: List[Ast.Stmt],
  span: Source.Span,
) -> Result[Table]
  here = cx.with(file: file, index: index)
  inner = Lowering.fresh(index, table.blocks, table.block_count)
  done = try Stmt.lower_function(here, inner, name, params, [], body, span, false)
  ok(Table(functions: table.functions.push(done.function), blocks: done.fx.blocks, block_count: done.fx.block_count))
end

# The functions of the program that a method call or a field access calls, by its id: a derived method (`u.to_yaml`,
# State.Resolved.Call) or a derivation of the type (`User.row_schema`, State.Resolved.TypeCall). No Call node names
# them, so without these the constants that their bodies read would not be kept (lower_const.agc). The call of a
# template names the instance it calls.
def derived_calls(checked: Checker.Checked, functions: List[Ast.FunctionDecl]) -> Map[Int, String]
  names = Set.new(functions.map do |decl: Ast.FunctionDecl| decl.name end)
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

def scan_all(
  decls: List[Ast.Decl],
  functions: List[Ast.FunctionDecl],
  constants: List[Ast.ConstDecl],
  watched: Set[String],
  called: Map[String, List[String]],
  derived: Map[Int, String],
) -> Scanned
  function_scans: List[Scans.Scan] = []
  templated: Map[Int, List[String]] = {}
  constant_scans: List[Scans.Scan] = []
  written: List[String] = []
  covered: List[Int] = []
  type_names: List[String] = []
  type_ids: List[Int] = []
  for decl in functions
    scan = Scans.scan_body(decl.body, watched, derived)
    if called.size > 0 and scan.calls.any? do |name: String| called.has_key?(name) end
      templated = templated.put(function_scans.size, scan.calls)
      scan = scan.with(calls: scan.calls.flat_map do |name: String| called.get(name, [name]) end)
    end

    function_scans = function_scans.push(scan)
    written = written.concat(scan.written).concat(Scans.written_signature(decl, watched))
    covered = covered.concat(scan.covered)
    type_names = type_names.concat(scan.type_names)
    type_ids = type_ids.concat(scan.type_ids)
  end

  for decl in constants
    scan = Scans.scan_value(decl.value, watched)
    constant_scans = constant_scans.push(scan)
    written = written.concat(scan.written)
    covered = covered.concat(scan.covered)
    type_names = type_names.concat(scan.type_names)
    type_ids = type_ids.concat(scan.type_ids)
    case decl.type
      some(ref) -> written = written.concat(Scans.written_in(ref, watched))
      none -> written = written
    end
  end

  for decl in decls
    written = written.concat(declared_names(decl, watched))
  end

  Scanned(
    function_scans: function_scans,
    templated: templated,
    constant_scans: constant_scans,
    written: written,
    type_names: type_names,
    type_ids: type_ids,
    covered: Set.new(covered),
  )
end

# A regex literal in a function body becomes a constant of the file of the function, so the pattern is compiled once
# however often the body runs. Its value is the call of the literal, and it comes after every constant of the program,
# those of std/regex among them. The constant takes the id and span of the literal.
def hoisted_regexes(functions: List[Located], scans: List[Scans.Scan]) -> List[LocatedConst]
  found: List[LocatedConst] = []
  at = 0
  while at < functions.size
    for regex in scans[at].regexes
      constant = Ast.ConstDecl(
        id: regex.id,
        name: Scans.regex_constant(regex),
        name_span: regex.span,
        type: none,
        value: regex.call,
        exported: false,
        doc: none,
        span: regex.span,
      )

      found = found.push(LocatedConst(file: functions[at].file, constant: constant))
    end

    at += 1
  end

  found
end

# The name in the program of each hoisted regex constant whose name there is another: with the id that the literal has
# when every file is parsed anew, so the bytes do not tell which trees the compile was given.
def regex_names(hoisted: List[LocatedConst], ranges: List[Linker.IdRange]) -> Map[String, String]
  names: Map[String, String] = {}
  for range in ranges
    if range.first != range.place
      for entry in hoisted
        id = entry.constant.id
        if id >= range.first and id < range.next
          names = names.put(entry.constant.name, Scans.regex_name(range.place + id - range.first))
        end
      end
    end
  end

  names
end

# The scan with the scans of the hoisted regex constants after those of the declared constants.
def with_hoisted(scanned: Scanned, hoisted: List[LocatedConst], watched: Set[String]) -> Scanned
  out = scanned
  for entry in hoisted
    scan = Scans.scan_value(entry.constant.value, watched)
    out = out.with(
      constant_scans: out.constant_scans.push(scan),
      written: out.written.concat(scan.written),
      covered: out.covered.union(Set.new(scan.covered)),
    )
  end

  out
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

# The builtin records that the called builtins build from a Fields default (Builtins.default_records).
def called_records(scans: List[Scans.Scan]) -> Set[String]
  found: Set[String] = Set.new([])
  for scan in scans
    for name in scan.calls
      for record in Builtins.default_records(name)
        found = found.add(record)
      end
    end
  end

  found
end

# The watched struct and enum names that the type of some expression mentions. The type of a covered expression is
# not walked below its top: the rest has the names of its child's type, walked at the child's id. Nested some(...),
# ok(...) or [...] hold one another's types, so walking each of them whole is quadratic in the depth.
def mentioned_in(
  types: List[Types.Type],
  ranges: List[Linker.IdRange],
  covered: Set[Int],
  watched: Set[String],
) -> List[String]
  found: Set[String] = Set.new([])
  for range in ranges
    for id in range.first...range.next
      if covered.include?(id)
        found = top_names(types[id], watched, found)
      else
        found = names_in(types[id], watched, found)
      end
    end
  end

  found.to_a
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
def reads_of(plan: Const.Plan) -> Map[String, Lowering.Read]
  reads: Map[String, Lowering.Read] = {}
  for name in plan.literals.keys
    reads = reads.put(name, Lowering.Read.Literal(plan.literals[name]))
  end

  for name in plan.slots.keys
    reads = reads.put(name, Lowering.Read.Slot(plan.slots[name]))
  end

  reads
end

# The alias of each std/ module that a file of the project imports with one (`import HTTP from "std/http"`), by the
# linker prefix of the module. The root file comes first, then the other files in link order, each in written order,
# and the first alias wins. The files of std/ and of packages do not count, so a std/ type that the project only
# imports by name (`import {Download}`) keeps its bare name.
def std_aliases(linked: Linker.Linked) -> Map[String, String]
  prefixes: Map[String, String] = {}
  for module in linked.modules
    if module.key.start_with?("std/") and module.prefix != ""
      prefixes = prefixes.put(module.key, module.prefix)
    end
  end

  written: Map[String, String] = {}
  for module in linked.modules
    if !module.key.start_with?("std/") and module.package == ""
      for decl in Declarations.imports_of(module.parsed.declarations)
        alias = decl.alias.unwrap_or("")
        prefix = prefixes.get(module.aliases.get(alias, ""), "")
        if prefix != "" and !written.has_key?(prefix)
          written = written.put(prefix, alias)
        end
      end
    end
  end

  written
end

# The files in the order the lowering first emits an instruction of each: the root, then the file of each function,
# then of each kept constant, then of each struct with a field default (a construction lowers the default in the file
# of its struct, which may have no function).
def source_order(
  linked: Linker.Linked,
  functions: List[Located],
  kept: List[Ast.ConstDecl],
  files_of: Map[String, String],
  structs: List[LocatedStruct],
) -> List[String]
  seen: Set[String] = Set.new([linked.modules[0].file])
  files: List[String] = [linked.modules[0].file]
  for entry in functions
    if !seen.include?(entry.file)
      seen = seen.add(entry.file)
      files = files.push(entry.file)
    end
  end

  for decl in kept
    file = files_of[decl.name]
    if !seen.include?(file)
      seen = seen.add(file)
      files = files.push(file)
    end
  end

  for entry in structs
    defaulted = entry.decl.fields.any? do |field: Ast.FieldDecl| Defaults.field_default?(field) end
    if !seen.include?(entry.file) and defaulted
      seen = seen.add(entry.file)
      files = files.push(entry.file)
    end
  end

  files
end

# The file each constant is declared in, by name.
def constant_files(constants: List[LocatedConst]) -> Map[String, String]
  files: Map[String, String] = {}
  for entry in constants
    files = files.put(entry.constant.name, entry.file)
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
  files_of: Map[String, String],
  index_of: Map[String, Int],
  declared: Int,
  main_index: Int,
) -> Ir.Function
  body: List[Ir.Instr] = [Ir.instr("step", [], 0, [span])]
  offset = 0
  for decl in plan.kept
    file = index_of[files_of[decl.name]]
    body = body.push(Ir.instr("call", [0, declared + offset], file, [decl.span]))
    body = body.push(Ir.instr("global-set", [0, plan.slots[decl.name]], file, [decl.span]))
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
