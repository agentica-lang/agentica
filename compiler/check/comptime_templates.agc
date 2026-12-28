## Templates (docs/grammar/06-semantics.md): a generic function whose body holds a `comptime for` or `comptime if`, or
## calls a template, and a function of a derivation group that reads `T.codec` or `JSON.schema(T)`, is checked once for
## any type with its comptime forms left out (Cx.template). A call that binds its type parameters asks for an instance,
## the template checked again with those types (Cx.bound_types) in a copy of its own with fresh ids, comptime forms
## included; the lowering calls the instance (State.St.instance_at) and never sees the template.

import Diag from "../diagnostics/diagnostic"
import Failure from "../diagnostics/problem"
import Linker from "../modules/linker"
import Ast from "../syntax/ast"
import AstCopy from "../syntax/ast_copy"
import Walk from "../syntax/ast_walk"
import Source from "../syntax/source"
import T from "../syntax/types"
import CheckTypes from "check_types"
import Comptime from "comptime"
import Derivations from "derivations"
import State from "check_state"

## How deep the types bound in an instance may nest, as for a decodable generic struct (check_types.agc), and how many
## types one may hold: Box[Box[T]] asked for by Box[T] would reach the budget one slow instance at a time, and
## Two[T, T] asked for by T doubles at each step.
DEPTH = 32
SIZE = 10000

## A template and the module it is declared in.
struct Template
  module: Linker.LinkedModule
  decl: Ast.FunctionDecl
end

## The checked instances, in the module of their template, and the problems of those that failed when `recover` let
## the run go on. unfit holds the templates with an instance that failed or was not checked.
struct Expanded
  st: State.St
  modules: List[Linker.LinkedModule]
  problems: List[Failure.Problem]
  failed: List[String]
  unfit: Set[String]
end

## The templates of the modules by linked name: the generic functions with a comptime form (in a function of a
## derivation group, `T.codec` and `JSON.schema(T)` too) or a derived method of a generic struct that their module can
## reach (which calls the function of its derivation with the function's type variables), then, to a fixed point, the
## generic functions that call or name one. `groups` are the derivation groups
## of the program (State.Cx.groups), which tell what each derived method is called on.
def find(modules: List[Linker.LinkedModule], groups: Map[String, Map[String, State.Derived]]) -> Map[String, Template]
  generic: Map[String, Template] = {}
  for module in modules
    for decl in module.declarations
      case decl
        Ast.Decl.Function(node) if node.type_parameters.size > 0 and node.body.size > 0 ->
          generic = generic.put(node.name, Template(module: module, decl: node))
        _ -> next
      end
    end
  end

  derived = Derivations.derived_by(groups, modules)
  derivations: Set[String] = Set.new([])
  for group in groups.values
    for found in group.values
      derivations = derivations.add(found.template)
    end
  end

  found: Map[String, Template] = {}
  changed = true
  while changed
    changed = false
    for name in generic.keys
      template = generic[name]
      next if found.has_key?(name)

      reads = derivations.include?(name)
      next if !uses?(template.decl, found, derived.get(template.module.prefix, {}), reads)

      found = found.put(name, generic[name])
      changed = true
    end
  end

  found
end

## True when the body of a generic function holds a comptime form or `T.build` of its own, not only calls of templates
## or derived methods; with `reads`, as for the function of a derivation, `T.codec` or `JSON.schema(T)` too.
def own_forms?(decl: Ast.FunctionDecl, reads: Bool = true) -> Bool = uses?(decl, {}, {}, reads)

## Asks for the instance of the template `callee` that a call or a reference binds (`found`, by type parameter):
## CHECK-COMPTIME-STRUCT when a type parameter that the template iterates is not bound to a struct with fields, at the
## first argument that binds it (`params` and `spans`, else `span`), and CHECK-EXPANSION-LIMIT when the bound types are
## too big or there are too many instances. The call has passed the JSON and field needs of the template
## (CheckTypes.check_json_needs), so the instance, shared by every call with the same types, may read private fields
## of the structs in the types those needs bind. A binding that still holds a type variable asks for nothing: only the
## check of a template's own body sees one.
def request(
  cx: State.Cx,
  st: State.St,
  id: Int,
  callee: String,
  found: Map[String, T.Type],
  params: List[T.Type],
  spans: List[Source.Span],
  span: Source.Span,
) -> Result[State.St]
  decl = cx.templates[callee]
  types = decl.type_parameters.map do |name: String| found.get(name).unwrap_or(T.Type.Unknown) end
  return ok(st) if types.any? do |type: T.Type| CheckTypes.has_variables?(type) or T.unknown?(type) end

  # A known instance passed the checks below when it was first asked for.
  known = existing(st, callee, types)
  if known.some?
    reached = try Comptime.ask(cx, st, known.unwrap!)
    return ok(reached.with(instance_at: reached.instance_at.put(id, known.unwrap!)))
  end

  if types.any? do |type: T.Type| too_big?(type) end
    message = "the types of an instance of #{T.display_name(callee)} nest deeper than #{DEPTH} levels or hold more "
    message += "than #{SIZE} types"
    help = "a template that calls itself with a bigger type, such as Box[T], asks for new instances without end"
    return error(State.fail_help(cx, st, "CHECK-EXPANSION-LIMIT", message, span, help))
  end

  iterated = st.iterated.get(callee, Set.new([]))
  if !st.iterated.has_key?(callee)
    iterated = iterated_parameters(decl)
  end

  for index in 0...types.size
    name = decl.type_parameters[index]
    type = types[index]
    if iterated.include?(name) and !fields?(cx, type)
      message = "#{T.display_name(callee)} loops over the fields of #{name}, and #{T.to_text(type)} is not a struct "
      message += "with fields"
      help = "pass a value of a struct with fields for #{name}"
      at = CheckTypes.binding_span(T.Type.Var(name), params, spans, span)
      return error(State.fail_help(cx, st, "CHECK-COMPTIME-STRUCT", message, at, help))
    end
  end

  name = instance_name(st, callee, types)
  opened: List[String] = []
  for type in types
    opened = opened.concat(CheckTypes.named_inside(cx, type))
  end

  size = st.sizes.get(callee, -1)
  if size < 0
    size = AstCopy.copy_function(decl, 0).next_id
  end

  asked = State.Instance(name: name, template: callee, types: types, opened: opened, file: cx.file, span: span)
  current = st.with(
    instance_at: st.instance_at.put(id, name),
    instances: st.instances.push(asked),
    sizes: st.sizes.put(callee, size),
    iterated: st.iterated.put(callee, iterated),
    reaches: st.reaches.put(name, State.Reach(size: size, asks: [], roots: [])),
  )

  Comptime.ask(cx, current, name)
end

## Checks every instance asked for, the ones that the checked instances ask for too, in order. Each is a copy of its
## template with fresh ids after the ids so far, named for its types and with no type parameters, checked in the module
## of the template with its type parameters bound. A problem in one says which instance it is and where it was asked
## for; with `recover` the others are still checked, and no instance of a template whose own body failed (`broken`).
def expand_all(
  cx: State.Cx,
  st: State.St,
  templates: Map[String, Template],
  recover: Bool,
  broken: List[String],
  check: Fn[State.Cx, State.St, Ast.FunctionDecl, Result[State.St]],
) -> Result[Expanded]
  current = st
  functions: Map[String, List[Ast.Decl]] = {}
  order: List[String] = []
  problems: List[Failure.Problem] = []
  failed: List[String] = []
  unfit: Set[String] = Set.new([])
  mirrored: List[String] = []
  at = 0
  while at < current.instances.size
    asked = current.instances[at]
    at += 1
    if broken.include?(asked.template)
      failed = failed.push(asked.name)
      unfit = unfit.add(asked.template)
      next
    end

    template = templates[asked.template]
    first = current.types.size
    if first < cx.copies_from
      first = cx.copies_from
    end

    copy = AstCopy.copy_function(template.decl, first)
    current = State.grow_types(current, copy.next_id)
    node = copy.node.with(name: asked.name, type_parameters: [])
    bound: Map[String, T.Type] = {}
    for index in 0...asked.types.size
      bound = bound.put(template.decl.type_parameters[index], asked.types[index])
    end

    generic = cx.functions[asked.template]
    signature = generic.with(
      type_parameters: [],
      params: generic.params.map do |param: T.Type| CheckTypes.substitute(param, bound) end,
      result: CheckTypes.substitute(generic.result, bound),
    )

    here = State.within(cx, template.module.file, template.module.prefix)
    here = here.with(
      quiet: true,
      holder: asked.name,
      bound_types: bound,
      opened: asked.opened,
      type_params: [],
      functions: cx.functions.put(asked.name, signature),
    )

    step = check.call(here, Comptime.start_instance(current, asked.name), node)
    if step.ok?
      step = Comptime.charge_copies(here, step.unwrap!, asked.name)
    end

    if !step.ok?
      problem = asked_at(Failure.unpack(step.message), asked)
      return error(Failure.pack(problem)) if !recover

      problems = problems.push(problem)
      failed = failed.push(asked.name)
      unfit = unfit.add(asked.template)
      next
    end

    current = step.unwrap!
    # The queries read the template as written, with the types of its first instance.
    if !mirrored.include?(asked.template)
      current = State.mirror(current, copy.ids)
      mirrored = mirrored.push(asked.template)
    end

    key = template.module.key
    if !functions.has_key?(key)
      order = order.push(key)
    end

    functions = functions.put(key, functions.get(key, []).push(Ast.Decl.Function(node)))
  end

  modules = order.map do |key: String|
    found = templates.values.find do |template: Template| template.module.key == key end
    found.unwrap!.module.with(declarations: functions[key])
  end

  ok(Expanded(st: current, modules: modules, problems: problems, failed: failed, unfit: unfit))
end

## The modules without their templates, which are never lowered: their instances are.
def without(modules: List[Linker.LinkedModule], templates: List[String]) -> List[Linker.LinkedModule]
  return modules if templates.empty?

  modules.map do |module: Linker.LinkedModule|
    kept = module.declarations.filter do |decl: Ast.Decl|
      case decl
        Ast.Decl.Function(node) -> !templates.include?(node.name)
        _ -> true
      end
    end

    module.with(declarations: kept)
  end
end

## The instances of each template, by the linked name of the template.
def called(instances: List[State.Instance]) -> Map[String, List[String]]
  out: Map[String, List[String]] = {}
  for asked in instances
    out = out.put(asked.template, out.get(asked.template, []).push(asked.name))
  end

  out
end

private

# Whether the body holds a comptime form (with `reads`, `T.codec` and `JSON.schema(T)` of a type parameter too), calls
# or names one of `templates`, or may call a derived method of a generic struct: a derivation of the type on a type
# name (`Box.from_map(map)`), or a member named like a derivation that a generic struct the module reaches has
# (`b.key`, `derived`). Types are not known yet, so the name decides. The method of a struct with no type parameters
# needs nothing: its call binds closed types.
def uses?(
  decl: Ast.FunctionDecl,
  templates: Map[String, Template],
  derived: Map[String, State.DerivedOn],
  reads: Bool,
) -> Bool
  work = decl.body.map do |stmt: Ast.Stmt| Walk.Node.Stmt(stmt) end
  at = 0
  while at < work.size
    node = work[at]
    at += 1
    case node
      Walk.Node.Stmt(Ast.Stmt.For(loop)) -> return true if loop.compile_time
      Walk.Node.Stmt(Ast.Stmt.If(branch)) -> return true if branch.compile_time
      Walk.Node.Expr(Ast.Expr.MethodCall(call)) ->
        return true if Comptime.build?(call) or derived_call?(call.target, call.name, derived)
      Walk.Node.Expr(Ast.Expr.FieldAccess(access)) ->
        return true if derived_call?(access.target, access.name, derived)
        return true if reads and access.name == "codec" and parameter?(access.target, decl.type_parameters)
      Walk.Node.Expr(Ast.Expr.Call(call)) ->
        return true if templates.has_key?(call.name)
        return true if reads and schema_of?(call, decl.type_parameters)
      Walk.Node.Expr(Ast.Expr.FunctionRef(ref)) -> return true if templates.has_key?(ref.name)
      _ -> at = at
    end

    work = work.concat(Walk.children(node))
  end

  false
end

# A type parameter written as a type name: the T of `T.codec` and `JSON.schema(T)`.
def parameter?(target: Ast.Expr, params: List[String]) -> Bool
  case target
    Ast.Expr.TypeName(name) -> name.args.empty? and params.include?(name.name)
    _ -> false
  end
end

def schema_of?(call: Ast.Call, params: List[String]) -> Bool
  call.name == "JSON.schema" and call.args.size == 1 and parameter?(call.args[0], params)
end

def derived_call?(target: Ast.Expr, name: String, derived: Map[String, State.DerivedOn]) -> Bool
  return false if !derived.has_key?(name)

  type_call = derived[name] == State.DerivedOn.Type
  case target
    Ast.Expr.TypeName(_) -> type_call
    _ -> !type_call
  end
end

# The type parameters whose fields a `comptime for` of the body iterates (`T.members`).
def iterated_parameters(decl: Ast.FunctionDecl) -> Set[String]
  found: List[String] = []
  work = decl.body.map do |stmt: Ast.Stmt| Walk.Node.Stmt(stmt) end
  at = 0
  while at < work.size
    node = work[at]
    at += 1
    case node
      Walk.Node.Stmt(Ast.Stmt.For(loop)) ->
        named = Comptime.head_parameter(loop, decl.type_parameters)
        if named.some?
          found = found.push(named.unwrap!)
        end

      Walk.Node.Expr(Ast.Expr.MethodCall(call)) ->
        if Comptime.build?(call) and decl.type_parameters.include?(Comptime.build_name(call))
          found = found.push(Comptime.build_name(call))
        end

      _ -> at = at
    end

    work = work.concat(Walk.children(node))
  end

  Set.new(found)
end

def fields?(cx: State.Cx, type: T.Type) -> Bool
  T.tag(type) == "Struct" and cx.structs.has_key?(T.name(type)) and !cx.structs[T.name(type)].empty?
end

# The name of the instance of `callee` for `types` asked for already.
def existing(st: State.St, callee: String, types: List[T.Type]) -> Optional[String]
  found = st.instances.find do |asked: State.Instance| asked.template == callee and same?(asked.types, types) end

  return none if !found.ok?

  some(found.unwrap!.name)
end

def same?(left: List[T.Type], right: List[T.Type]) -> Bool
  return false if left.size != right.size

  for index in 0...left.size
    return false if !T.same?(left[index], right[index])
  end

  true
end

# `template[User]`; brackets cannot be in a name the program writes. Two instances whose types print alike (structs of
# two modules with one name) get a number.
def instance_name(st: State.St, callee: String, types: List[T.Type]) -> String
  texts = types.map do |type: T.Type| T.to_text(type) end
  base = "#{callee}[#{texts.join(", ")}]"
  name = base
  count = 1
  while taken?(st, name)
    count += 1
    name = "#{base}##{count}"
  end

  name
end

# Whether the type nests deeper than DEPTH or holds more than SIZE types, counted with an early stop, before any
# text of it is made: a template that calls itself with Two(a: value, b: value) doubles its type at each step.
def too_big?(type: T.Type) -> Bool
  work: List[T.Type] = [type]
  depths: List[Int] = [1]
  at = 0
  while at < work.size
    return true if at >= SIZE or depths[at] > DEPTH

    for child in parts(work[at])
      work = work.push(child)
      depths = depths.push(depths[at] + 1)
    end

    at += 1
  end

  false
end

# The types directly inside a type.
def parts(type: T.Type) -> List[T.Type]
  case type
    T.Type.Result(item) -> [item]
    T.Type.Optional(item) -> [item]
    T.Type.Task(item) -> [item]
    T.Type.Channel(item) -> [item]
    T.Type.Address(item) -> [item]
    T.Type.Lazy(item) -> [item]
    T.Type.Codec(item) -> [item]
    T.Type.List(item) -> [item]
    T.Type.Set(item) -> [item]
    T.Type.Map(key, value) -> [key, value]
    T.Type.ATS(key, value) -> [key, value]
    T.Type.Fn(params, result) -> params.push(result)
    T.Type.Struct(_, args) -> args
    T.Type.Enum(_, args) -> args
    _ -> []
  end
end

def taken?(st: State.St, name: String) -> Bool = st.instances.any? do |asked: State.Instance| asked.name == name end

# The problem of an instance, with help that names the instance and the call that asked for it (by the file's name, so
# the text is the same on every machine).
def asked_at(problem: Failure.Problem, asked: State.Instance) -> Failure.Problem
  return problem if Comptime.at_root?(problem)

  start = asked.span.start
  file = asked.file.split("/").last.split("\\").last
  name = T.display_name(asked.name)
  if name.length > 80
    name = name.slice(0, 77) + "..."
  end

  place = "in #{name}, asked for at #{file}:#{start.line}:#{start.column}"
  case problem.help
    Diag.Help.Hint(text) -> problem.with(help: Diag.Help.Hint("#{text}; #{place}"))
    Diag.Help.NoHelp -> problem.with(help: Diag.Help.Hint(place))
  end
end
