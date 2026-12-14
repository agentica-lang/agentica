## Templates (docs/grammar/06-semantics.md): a generic function whose body holds a `comptime for` or `comptime if`, or
## calls a template, is not checked once for any type. A call that binds its type parameters asks for an instance, the
## template checked again with those types (Cx.bound_types) in a copy of its own with fresh ids; the lowering calls the
## instance (State.St.instance_at) and never sees the template.

import Diag from "../diagnostics/diagnostic"
import Failure from "../diagnostics/problem"
import Linker from "../modules/linker"
import Ast from "../syntax/ast"
import AstCopy from "../syntax/ast_copy"
import Walk from "../syntax/ast_walk"
import Source from "../syntax/source"
import T from "../syntax/types"
import CheckTypes from "check_types"
import State from "check_state"

## The most instances a program may ask for: polymorphic recursion (a template that calls itself with List[T]) would
## ask for new ones without end.
LIMIT = 1000

## How deep the types bound in an instance may nest, as for a decodable generic struct (check_types.agc): Box[Box[T]]
## asked for by Box[T] would otherwise reach LIMIT one slow instance at a time.
DEPTH = 32

## A template and the module it is declared in.
struct Template
  module: Linker.LinkedModule
  decl: Ast.FunctionDecl
end

## The checked instances, in the module of their template, and the problems of those that failed when `recover` let
## the run go on.
struct Expanded
  st: State.St
  modules: List[Linker.LinkedModule]
  problems: List[Failure.Problem]
  failed: List[String]
end

## The templates of the modules by linked name: the generic functions with a comptime form, then, to a fixed point,
## the generic functions that call or name one.
def find(modules: List[Linker.LinkedModule]) -> Map[String, Template]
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

  found: Map[String, Template] = {}
  changed = true
  while changed
    changed = false
    for name in generic.keys
      next if found.has_key?(name) or !uses?(generic[name].decl, found)

      found = found.put(name, generic[name])
      changed = true
    end
  end

  found
end

## Asks for the instance of the template `callee` that a call or a reference binds (`found`, by type parameter):
## CHECK-COMPTIME-STRUCT when a type parameter that the template iterates is not bound to a struct with fields, and
## CHECK-PRIVATE-FIELD when a bound struct has private fields that this module may not read, both at the first argument
## that binds it (`params` and `spans`, else `span`). A binding that still holds a type variable asks for nothing: only
## the check of a generic body that is no template sees one.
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

  iterated = iterated_parameters(decl)
  opened: List[String] = []
  for index in 0...types.size
    name = decl.type_parameters[index]
    type = types[index]
    at = CheckTypes.binding_span_of(T.Type.Var(name), params, spans, span)
    if iterated.include?(name) and !fields?(cx, type)
      message = "#{T.display_name(callee)} loops over the fields of #{name}, and #{T.to_text(type)} is not a struct "
      message += "with fields"
      help = "pass a value of a struct with fields for #{name}"
      return error(State.fail_help(cx, st, "CHECK-COMPTIME-STRUCT", message, at, help))
    end

    if T.tag(type) == "Struct"
      hidden = State.private_fields(cx, T.name(type))
      return error(State.private_field(cx, st, T.name(type), hidden[0], at)) if hidden.size > 0

      opened = opened.push(T.name(type))
    end
  end

  known = existing(st, callee, types)
  return ok(st.with(instance_at: st.instance_at.put(id, known.unwrap!))) if known.some?

  if types.any? do |type: T.Type| nesting(T.to_text(type)) > DEPTH end
    message = "the types of an instance of #{T.display_name(callee)} nest deeper than #{DEPTH} levels"
    help = "a template that calls itself with a bigger type, such as Box[T], asks for new instances without end"
    return error(State.fail_help(cx, st, "CHECK-EXPANSION-LIMIT", message, span, help))
  end

  if st.instances.size >= LIMIT
    message = "the program asks for more than #{LIMIT} instances of templates"
    help = "a template that calls itself with a bigger type, such as List[T], asks for new instances without end"
    return error(State.fail_help(cx, st, "CHECK-EXPANSION-LIMIT", message, span, help))
  end

  name = instance_name(st, callee, types)
  asked = State.Instance(
    name: name,
    template: callee,
    types: types,
    opened: opened.concat(cx.opened),
    file: cx.file,
    span: span,
  )

  ok(st.with(instance_at: st.instance_at.put(id, name), instances: st.instances.push(asked)))
end

## Checks every instance asked for, the ones that the checked instances ask for too, in order. Each is a copy of its
## template with fresh ids after the ids so far, named for its types and with no type parameters, checked in the module
## of the template with its type parameters bound. A problem in one says which instance it is and where it was asked
## for; with `recover` the others are still checked.
def expand_all(
  cx: State.Cx,
  st: State.St,
  templates: Map[String, Template],
  recover: Bool,
  check: Fn[State.Cx, State.St, Ast.FunctionDecl, Result[State.St]],
) -> Result[Expanded]
  current = st
  functions: Map[String, List[Ast.Decl]] = {}
  order: List[String] = []
  problems: List[Failure.Problem] = []
  failed: List[String] = []
  mirrored: List[String] = []
  at = 0
  while at < current.instances.size
    asked = current.instances[at]
    at += 1
    template = templates[asked.template]
    first = current.types.size
    if first < cx.copies_from
      first = cx.copies_from
    end

    copy = AstCopy.copy_function(template.decl, first)
    current = current.with(types: current.types.concat(State.no_types(copy.next_id - current.types.size)))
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
      bound_types: bound,
      opened: asked.opened,
      type_params: [],
      functions: cx.functions.put(asked.name, signature),
    )

    step = check.call(here, current, node)
    if !step.ok?
      problem = asked_at(Failure.unpack(step.message), asked)
      return error(Failure.pack(problem)) if !recover

      problems = problems.push(problem)
      failed = failed.push(asked.name)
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

  ok(Expanded(st: current, modules: modules, problems: problems, failed: failed))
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

## The names a scan of a body found called, with each template replaced by its instances (`instance_at`), which are
## the functions the lowering keeps.
def called(names: List[String], instance_at: Map[Int, String]) -> List[String]
  return names if instance_at.empty?

  out: List[String] = []
  for name in names
    instances = instance_at.values.filter do |instance: String| instance.start_with?("#{name}[") end
    out = out.concat(instances)
    if instances.empty?
      out = out.push(name)
    end
  end

  out
end

private

# Whether the body holds a comptime form or calls or names one of `templates`.
def uses?(decl: Ast.FunctionDecl, templates: Map[String, Template]) -> Bool
  work = decl.body.map do |stmt: Ast.Stmt| Walk.Node.Stmt(stmt) end
  at = 0
  while at < work.size
    node = work[at]
    at += 1
    case node
      Walk.Node.Stmt(Ast.Stmt.For(loop)) -> return true if loop.compile_time
      Walk.Node.Stmt(Ast.Stmt.If(branch)) -> return true if branch.compile_time
      Walk.Node.Expr(Ast.Expr.Call(call)) -> return true if templates.has_key?(call.name)
      Walk.Node.Expr(Ast.Expr.FunctionRef(ref)) -> return true if templates.has_key?(ref.name)
      _ -> at = at
    end

    work = work.concat(Walk.children(node))
  end

  false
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
        if loop.compile_time
          case loop.iterable
            Ast.Expr.FieldAccess(access) ->
              case access.target
                Ast.Expr.TypeName(name) ->
                  if decl.type_parameters.include?(name.name)
                    found = found.push(name.name)
                  end

                _ -> found = found
              end

            _ -> found = found
          end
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

# How deeply the brackets of a type's text nest.
def nesting(text: String) -> Int
  deepest = 0
  open = 0
  for char in text.chars
    if char == "["
      open += 1
      if open > deepest
        deepest = open
      end
    elsif char == "]"
      open -= 1
    end
  end

  deepest
end

def taken?(st: State.St, name: String) -> Bool = st.instances.any? do |asked: State.Instance| asked.name == name end

# The problem of an instance, with help that names the instance and the call that asked for it (by the file's name, so
# the text is the same on every machine).
def asked_at(problem: Failure.Problem, asked: State.Instance) -> Failure.Problem
  start = asked.span.start
  file = asked.file.split("/").last.split("\\").last
  place = "in #{T.display_name(asked.name)}, asked for at #{file}:#{start.line}:#{start.column}"
  case problem.help
    Diag.Help.Hint(text) -> problem.with(help: Diag.Help.Hint("#{text}; #{place}"))
    Diag.Help.NoHelp -> problem.with(help: Diag.Help.Hint(place))
  end
end
