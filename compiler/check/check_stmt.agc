## Statements, blocks, case and functions. Expressions are checked through State.expr, because they are in a module
## that imports this one.

import Model from "../catalog/builtin_model"
import Builtins from "../catalog/builtins"
import Diag from "../diagnostics/diagnostic"
import Failure from "../diagnostics/problem"
import Ast from "../syntax/ast"
import AstCopy from "../syntax/ast_copy"
import AstWalk from "../syntax/ast_walk"
import Source from "../syntax/source"
import T from "../syntax/types"
import DefaultChecks from "check_defaults"
import Comptime from "comptime"
import Flow from "check_flow"
import Infer from "check_infer"
import State from "check_state"
import Types from "check_types"
import Unused from "check_unused"
import Variables from "check_variables"

## Checks a function: its body with the parameters in scope, then that every path returns a value when the result is
## not Void. An extern function has no body: its signature is all there is. The body of a generic function is checked
## once, with its type parameters in scope as types that stand only for themselves.
def check_function(cx: State.Cx, st: State.St, node: Ast.FunctionDecl) -> Result[State.St]
  return check_function_body(cx.with(type_params: node.type_parameters), st, node) if node.type_parameters.size > 0

  check_function_body(cx, st, node)
end

## Checks the statements in order. A statement that follows a terminator (return, break, next, or an if or case that
## ends on every path) is CHECK-UNREACHABLE-CODE; it is not checked, so every error before the terminator comes first.
def check_block(cx: State.Cx, st: State.St, statements: List[Ast.Stmt]) -> Result[State.St]
  current = st
  index = 0
  while index < statements.size
    current = try check_statement(cx, current, statements[index])
    try check_reachable(cx, current, statements, index)
    index += 1
  end

  ok(current)
end

## Checks the body of a block literal (do |x| ... end) against the parameter types and result type its context knows
## (`none` and Unknown when it knows none). A known_result of Result[Unknown] says the block must give a Result whose
## type the body decides (Slot.InferResult). The block's type is Fn(parameters, result), and it is recorded for the
## block's id. each_receiver is the list of a List.each call, for the help of CHECK-CAPTURED-ASSIGNMENT. required is
## true when the call refuses a block that gives no value, whatever its type (State.Capture).
def check_block_body(
  cx: State.Cx,
  st: State.St,
  block: Ast.BlockLit,
  known_params: Optional[List[T.Type]],
  known_result: T.Type,
  each_receiver: Optional[Ast.Expr],
  required: Bool = false,
) -> Result[State.Out]
  check_block_in(cx, st, block, known_params, known_result, each_receiver, false, required)
end

## check_block_body for the block of a Lazy method when step is true: a `try` in it (not in a block nested in it) ends
## the pipeline, whatever the block's result type (State.St.step).
##
## A block whose result is not known and that gives an error(...) call (Flow.gives_error?) is checked twice: a first
## run (State.St.probe) learns the Result type from the other paths, such as an ok(...), and the second run checks the
## block against it. The first run is the more lenient one, so a problem it finds is real and is the one reported. When
## it finds no Result type, the block is checked as usual and the error(...) is refused.
def check_block_in(
  cx: State.Cx,
  st: State.St,
  block: Ast.BlockLit,
  known_params: Optional[List[T.Type]],
  known_result: T.Type,
  each_receiver: Optional[Ast.Expr],
  step: Bool,
  required: Bool,
) -> Result[State.Out]
  open = T.unknown?(known_result) or settling?(known_result)
  if !st.probe and open and Flow.gives_error?(block.body)
    probed = check_block_run(
      cx,
      st.with(probe: true),
      block,
      known_params,
      known_result,
      each_receiver,
      step,
      required,
    )

    case probed
      ok(out) ->
        learned = T.result(out.type)
        if (T.is?(learned, "Result") or T.is?(learned, "Optional")) and !T.unknown?(T.item(learned))
          return check_block_run(cx, st, block, known_params, learned, each_receiver, step, required)
        end

      error(problem) -> return error(problem)
    end
  end

  check_block_run(cx, st, block, known_params, known_result, each_receiver, step, required)
end

## Checks a case that gives a value (the right side of an assignment, or after `return`): every arm ends with an
## expression, all of one type, which is `expected` when it is known (CHECK-TYPE-MISMATCH at the arm's expression
## otherwise). Exhaustiveness is the rule of a statement.
def check_case_value(cx: State.Cx, st: State.St, node: Ast.CaseStmt, expected: T.Type) -> Result[State.Out]
  done = try case_arms(cx, st, node, valued_arms(expected))
  ok(State.Out(st: done.st, type: done.type))
end

## Checks `T.build do |field| ... end` (Comptime.build?): a copy of the block for each field of the struct, with fresh
## ids, checked in a scope of its own with the block's name standing for that field. The last statement of each copy,
## after its trailing `comptime if` takes the field's branch, gives the field's type or a Result of it; the build is a
## Result of the struct, recorded for the lowering (State.St.built). Building sets every field, so private fields
## follow construction: CHECK-PRIVATE-FIELD outside the struct's module. In a template's own check the copies are left
## to its instances, and a type parameter it builds is a field need.
def check_build(cx: State.Cx, st: State.St, node: Ast.MethodCall) -> Result[State.Out]
  block = Comptime.build_block(node).unwrap!
  if st.capture.some?
    message = "T.build cannot be inside a block or a lambda"
    help = "build the struct in the body of the function"
    return error(State.fail_help(cx, st, "CHECK-COMPTIME-PLACE", message, node.span, help))
  end

  if block.params.size != 1 or block.params[0].type.some?
    message = "T.build takes a block with one parameter, the field, and no type"
    return error(State.fail_help(cx, st, "CHECK-ARITY", message, node.span, "write T.build do |field| ... end"))
  end

  variable = block.params[0]
  try State.reserve_local(cx, st, variable.name, variable.name_span)
  if cx.comptime_fields.has_key?(variable.name) or State.lookup(st, variable.name).some?
    message = "\"#{variable.name}\" is already visible; Agentica does not allow shadowing"
    help = "choose another name for the field of the block"
    return error(State.fail_help(cx, st, "CHECK-SHADOWED-NAME", message, variable.name_span, help))
  end

  name = Comptime.build_name(node)
  head = Source.Span(start: Ast.expr_span(node.target).start, stop: node.name_span.stop)
  if cx.template
    current = Comptime.left_to_instances(st, block.body, [])
    return ok(State.Out(st: current, type: T.Type.Result(T.Type.Var(name)))) if cx.type_params.include?(name)

    built = try Comptime.build_owner(cx, current, node)
    try buildable(cx, current, built, head)
    return ok(State.Out(st: current, type: T.Type.Result(built)))
  end

  owner = try Comptime.build_owner(cx, st, node)
  struct_name = T.name(owner)
  try buildable(cx, st, owner, head)

  current = st
  fields: List[State.BuiltField] = []
  for field in Types.instance_fields(cx, owner, cx.structs[struct_name])
    first = current.types.size
    if first < cx.copies_from
      first = cx.copies_from
    end

    copy = AstCopy.copy_body(block.body, first)
    current = try Comptime.spend(cx, current, copy.next_id - first)
    current = State.grow_types(current, copy.next_id)
    bound = State.ComptimeField(owner: struct_name, name: field.name, type: field.type)
    inside = cx.with(comptime_fields: cx.comptime_fields.put(block.params[0].name, bound), quiet: false)
    made = built_field(inside, State.enter(current.with(loops: 0)), copy.body, field, block.span)
    return error(Comptime.in_copy(made.message, head, struct_name, field.name)) if !made.ok?

    current = State.leave(made.unwrap!.st, current).with(loops: current.loops)
    if fields.empty?
      current = State.mirror(current, copy.ids)
    end

    fields = fields.push(made.unwrap!.field)
  end

  built = State.Built(owner: struct_name, fields: fields)
  ok(State.Out(st: current.with(built: current.built.put(node.id, built)), type: T.Type.Result(owner)))
end

private

# The kind of the error of a value that failed with the type of an earlier branch and gets no second check: the value
# may be right (open_value).
UNSURE = "check.unsure"

# The codes that say that an expression has no type of its own.
NEEDS_TYPE = Set.new([
  "CHECK-BLOCK-TYPE",
  "CHECK-EMPTY-LIST-TYPE",
  "CHECK-EMPTY-MAP-TYPE",
  "CHECK-EMPTY-SET-TYPE",
  "CHECK-ENUM-TYPE-INFERENCE",
  "CHECK-EXPECTED-TYPE",
  "CHECK-OPTIONAL-TYPE",
  "CHECK-RESULT-TYPE",
])

# A checked copy of a `T.build` block: the state after it and the field it gives.
struct BuiltCopy
  st: State.St
  field: State.BuiltField
end

# What the arms of a case have covered so far: the variants named, the literals seen, and whether a wildcard arm came.
# `variants` has every unguarded variant pattern, nested ones too, for the exhaustiveness of nested patterns.
# A case that gives a value (`valued`) also carries the type its arms must have, which is the expected type or else the
# type of the first arm.
# `field` is the field a case at the end of a `T.build` copy gives, whose arms end as the copy does (built_value).
struct Arms
  covered: List[String]
  variants: List[Ast.VariantPattern]
  literals: List[Ast.LitValue]
  wildcard: Bool
  valued: Bool
  type: T.Type
  field: Optional[Model.Named] = none
end

# The arm after checking: the state and what the arms cover now.
struct ArmDone
  st: State.St
  arms: Arms
end

# Where a pattern of an arm is reported: the arm, or the pattern itself when the arm has several.
struct Spot
  span: Source.Span
  several: Bool
end

# An arm body checked: the state, and in a case that gives a value the type of its last expression.
struct Body
  st: State.St
  type: T.Type
end

# A case checked: the state and, for a case that gives a value, the type of its arms.
struct CaseDone
  st: State.St
  type: T.Type
end

# The value of a branch with its own type, and the problem when that is not the type of the branches before it.
struct Opened
  out: State.Out
  clash: Optional[String]
end

# Fails at statements[index + 1] when statements[index], already checked, never falls through to it.
def check_reachable(cx: State.Cx, st: State.St, statements: List[Ast.Stmt], index: Int) -> Result[Void]
  return ok() if index + 1 >= statements.size or !Flow.ends?(statements[index])

  terminator = statements[index]
  line = statement_span(terminator).start.line
  error(
    State.fail_help(
      cx,
      st,
      "CHECK-UNREACHABLE-CODE",
      "this statement never runs",
      statement_span(statements[index + 1]),
      Flow.unreachable_help(terminator, line),
    ),
  )
end

def check_function_body(cx: State.Cx, st: State.St, node: Ast.FunctionDecl) -> Result[State.St]
  return ok(st) if extern?(node)

  signature = cx.functions[node.name]
  shown = signature_text(node, signature)
  start = st
  if cx.holder == ""
    start = State.start_root(st, node.name, cx.file, node.name_span, shown)
  end

  here = State.forget_locals(start.with(loops: 0, result: State.Slot.Known(signature.result), signature: shown))

  # Analysis.bodies reads the result type at the id of its annotation; it is in `bound`, not `types`, which holds the
  # types of expressions.
  here = State.record_bound(here, node.result.id, [signature.result])

  checked = try DefaultChecks.check_types(cx, here, node, signature.params)
  inner = State.enter(checked)
  index = 0
  while index < node.params.size
    param = node.params[index]
    inner = try State.introduce(cx, inner, param.name, signature.params[index], param.span, false)
    inner = State.record_bound(inner, param.id, [signature.params[index]])
    index += 1
  end

  inner = try check_block(cx, inner, node.body)
  if !T.is?(signature.result, "Void") and !Flow.block_returns?(node.body)
    return error(
      State.fail_maybe(
        cx,
        inner,
        "CHECK-MISSING-RETURN",
        "function \"#{T.display_name(node.name)}\" must return #{T.to_text(signature.result)} on every path",
        node.span,
        Flow.missing_return_help(node.body, T.to_text(signature.result)),
      ),
    )
  end

  try Variables.check(cx, inner)
  ok(State.leave(inner, here))
end

# A known_result of Result[Unknown] or Optional[Unknown]: the block must give a Result or an Optional whose type the
# body decides.
def settling?(known_result: T.Type) -> Bool
  (T.is?(known_result, "Result") or T.is?(known_result, "Optional")) and T.unknown?(T.item(known_result))
end

def check_block_run(
  cx: State.Cx,
  st: State.St,
  block: Ast.BlockLit,
  known_params: Optional[List[T.Type]],
  known_result: T.Type,
  each_receiver: Optional[Ast.Expr],
  step: Bool,
  required: Bool,
) -> Result[State.Out]
  if block.params.any? { |param: Ast.BlockParam| param.type.none? } and !contextual?(known_params)
    st = Infer.with_known(cx, st)
  end

  types = try block_parameter_types(cx, st, block, known_params)
  slot = State.Slot.Infer
  if settling?(known_result)
    slot = State.Slot.InferResult
  elsif !T.unknown?(known_result)
    slot = State.Slot.Known(known_result)
  end

  inside = st.with(
    loops: 0,
    result: slot,
    step: step,
    capture: some(
      State.Capture(boundary: st.depth, params: block.params, each_receiver: each_receiver, required: required),
    ),
  )

  inside = State.enter(inside)
  index = 0
  while index < types.size
    param = block.params[index]
    inside = try State.introduce_local(
      cx,
      inside,
      param.name,
      types[index],
      param.span,
      false,
      State.Origin.BlockParameter,
      param.span,
      none,
    )

    inside = State.record_bound(inside, param.id, [types[index]])
    index += 1
  end

  done = try block_statements(cx, inside, block.body)
  result = block_result(done.st.result, done.type)
  if !T.is?(result, "Void") and T.unknown?(done.type) and !Flow.block_returns?(block.body)
    return error(
      State.fail_help(
        cx,
        done.st,
        "CHECK-MISSING-RETURN",
        "this block must give #{T.to_text(result)} on every path",
        block.span,
        Flow.block_return_help(block.body, T.to_text(result)),
      ),
    )
  end

  block_type = T.Type.Fn(types, result)
  after = State.leave(done.st, st).with(result: st.result, capture: st.capture, loops: st.loops, step: st.step)
  ok(State.Out(st: State.record_type(after, block.id, block_type), type: block_type))
end

# The statement checked; a nesting past the limit is CHECK-TOO-DEEP.
def check_statement(cx: State.Cx, st: State.St, statement: Ast.Stmt) -> Result[State.St]
  if st.nest >= State.nesting_limit()
    return error(
      State.fail_help(
        cx,
        st,
        "CHECK-TOO-DEEP",
        "nesting is deeper than #{State.nesting_limit()} levels",
        statement_span(statement),
        "split the code into smaller functions or simpler expressions",
      ),
    )
  end

  done = try statement_inside(cx, st.with(nest: st.nest + 1), statement)
  ok(done.with(nest: st.nest))
end

def statement_inside(cx: State.Cx, st: State.St, statement: Ast.Stmt) -> Result[State.St]
  case statement
    Ast.Stmt.Binding(node) -> check_binding(cx, st, node)
    Ast.Stmt.Return(node) -> check_return(cx, st, node)
    Ast.Stmt.Expression(node) -> check_expression_statement(cx, st, node)
    Ast.Stmt.If(node) -> check_if(cx, st, node)
    Ast.Stmt.Case(node) -> check_case(cx, st, node)
    Ast.Stmt.While(node) -> check_while(cx, st, node)
    Ast.Stmt.For(node) -> check_for(cx, st, node)
    Ast.Stmt.Control(node) -> check_loop_control(cx, st, node)
  end
end

def check_expression_statement(cx: State.Cx, st: State.St, node: Ast.ExprStmt) -> Result[State.St]
  out = try State.expr_completion(cx, st, node.value, T.Type.Unknown)
  try Unused.check_unused_value(cx, out.st, node.value, out.type)
  ok(out.st)
end

def check_loop_control(cx: State.Cx, st: State.St, node: Ast.LoopControl) -> Result[State.St]
  return ok(st) if st.loops > 0

  if st.capture.none? and !cx.comptime_fields.empty?
    message = "#{node.kind} cannot leave a copy of a comptime for body"
    help = "a comptime for runs its body once per field, with no loop at run time; use if around the statements"
    return error(State.fail_help(cx, st, "CHECK-COMPTIME-PLACE", message, node.span, help))
  end

  help = "use it inside while or for; a function cannot break its caller's loop, so return a value and test it there"
  case st.capture
    some(_) -> help = "inside a block, return leaves the block (Ruby's next); a block cannot break its caller's loop"
    none -> help = help
  end

  error(
    State.fail_help(cx, st, "CHECK-LOOP-CONTROL", "#{node.kind} is only valid inside while or for", node.span, help),
  )
end

def check_binding(cx: State.Cx, st: State.St, node: Ast.Binding) -> Result[State.St]
  try State.reserve_local(cx, st, node.name, node.span)
  if node.name == "_"
    out = try State.expr(cx, st, node.value, T.Type.Unknown)
    return ok(out.st)
  end

  declared = T.Type.Unknown
  case node.type
    some(annotation) -> declared = try Types.resolve_type(cx, st, annotation, false)
    none -> declared = declared
  end

  existing = State.lookup(st, node.name)
  return check_assignment(cx, st, node, existing.unwrap!) if existing.some?

  out = try State.expr(cx, st, node.value, declared)
  type = declared
  if T.unknown?(declared)
    type = out.type
  end

  introduced = try State.introduce_local(
    cx,
    out.st,
    node.name,
    type,
    node.span,
    false,
    State.Origin.Variable,
    node.span,
    some(node.value),
  )

  ok(State.record_bound(introduced, node.id, [type]))
end

# A binding of a name that is already in scope is an assignment: not from inside a block, not with an annotation, not
# to a for variable.
def check_assignment(cx: State.Cx, st: State.St, node: Ast.Binding, existing: State.Binding) -> Result[State.St]
  case st.capture
    some(capture) ->
      if existing.level <= capture.boundary
        return error(
          State.fail_help(
            cx,
            st,
            "CHECK-CAPTURED-ASSIGNMENT",
            Flow.captured_message(node.name, capture),
            node.span,
            Flow.captured_help(node.name, capture),
          ),
        )
      end

    none -> existing = existing
  end

  case node.type
    some(_) ->
      return error(
        State.fail(
          cx,
          st,
          "CHECK-ANNOTATION-ON-EXISTING",
          "an annotation is only allowed when \"#{node.name}\" is introduced",
          node.span,
        ),
      )
    none -> existing = existing
  end

  if existing.immutable
    return error(
      State.fail_help(
        cx,
        st,
        "CHECK-IMMUTABLE-ASSIGNMENT",
        "\"#{node.name}\" cannot be assigned",
        node.span,
        "\"for\" variables cannot be assigned; copy the value to a new name",
      ),
    )
  end

  writing = State.assigning(st, existing)
  if Variables.read_by_a_call?(cx, node.name, node.value)
    writing = writing.with(assigning: st.assigning)
  end

  out = try State.expr(cx, writing, node.value, existing.type)
  ok(State.assigned(out.st, existing))
end

def check_return(cx: State.Cx, st: State.St, node: Ast.Return) -> Result[State.St]
  case st.result
    State.Slot.Infer -> return_inferred(cx, st, node)
    State.Slot.InferResult -> return_inferred_result(cx, st, node)
    State.Slot.Known(expected) -> return_known(cx, st, node, expected)
    State.Slot.Open(branches) -> return_open(cx, st, node, branches)
  end
end

# A return in the branches of a last `if` or `case` of a block that may be Void. A written one settles the result, so
# the branches before it are held to it: `return value` makes the block give that type, and a `return` with no value
# makes it Void.
def return_open(cx: State.Cx, st: State.St, node: Ast.Return, branches: State.Branches) -> Result[State.St]
  return return_nothing(cx, st, branches) if node.value.none?

  value = node.value.unwrap!
  opened = try open_value(cx, st, value, branches)
  out = opened.out
  return ok(out.st) if unsettled?(out)

  if node.implicit
    return ok(out.st.with(result: State.Slot.Open(with_value(branches, value, opened))))
  elsif T.is?(out.type, "Void")
    return return_nothing(cx, out.st, branches)
  end

  clash = first(branches.clash, opened.clash)
  if clash.some?
    return error(clash.unwrap!)
  elsif branches.void_at.some?
    return error(State.mismatch(cx, out.st, out.type, T.Type.Void, branches.void_at.unwrap!))
  end

  ok(out.st.with(result: State.Slot.Known(out.type)))
end

def return_nothing(cx: State.Cx, st: State.St, branches: State.Branches) -> Result[State.St]
  try drop_values(cx, st, branches)
  ok(st.with(result: State.Slot.Known(T.Type.Void)))
end

def with_value(branches: State.Branches, value: Ast.Expr, opened: Opened) -> State.Branches
  type = opened.out.type
  given = branches.with(values: branches.values.push(State.Given(value: value, type: type)))
  if T.is?(type, "Void")
    return given.with(void_at: first(branches.void_at, some(Ast.expr_span(value))))
  elsif T.unknown?(branches.type)
    return given.with(type: type)
  end

  given.with(clash: first(branches.clash, opened.clash))
end

def first[T](a: Optional[T], b: Optional[T]) -> Optional[T]
  return a if a.some?

  b
end

# The type of an earlier branch is a hint for a value with no type of its own, such as `none` or `[]`. It may make a
# value of another type fail, which is no error yet (Slot.Open), so a value that fails is checked again without it.
def open_value(cx: State.Cx, st: State.St, value: Ast.Expr, branches: State.Branches) -> Result[Opened]
  hint = branches.type
  retry = !T.unknown?(hint) and !st.retried
  checked = State.expr_hinted(cx, st.with(retried: st.retried or retry), value, hint)
  case checked
    ok(out) -> ok(compared(cx, State.Out(st: out.st.with(retried: st.retried), type: out.type), value, hint))
    error(problem) ->
      return error(problem) if T.unknown?(hint)
      return error(problem.with(kind: UNSURE)) if !retry

      alone = State.expr_hinted(cx, st, value, T.Type.Unknown)
      return error(value_problem(branches, problem, alone.message)) if !alone.ok?

      opened = compared(cx, alone.unwrap!, value, hint)
      return ok(opened) if opened.clash.none? or in_block?(value, problem.message)

      ok(opened.with(clash: some(problem.message)))
  end
end

def compared(cx: State.Cx, out: State.Out, value: Ast.Expr, hint: T.Type) -> Opened
  agrees = State.ensure(cx, out.st, out.type, hint, Ast.expr_span(value))
  return Opened(out: out, clash: none) if agrees.ok? or T.is?(out.type, "Void")

  Opened(out: out, clash: some(agrees.message))
end

# The problem of a value that fails with the hint and alone. When the one alone only says that the value needs a type,
# which the hint gave, the other one is the real one. But a problem that depends on the hint, as an unknown name does
# not, may be false (UNSURE), or not matter because the block is Void already.
def value_problem(branches: State.Branches, hinted: Error, alone: String) -> String
  return alone if !NEEDS_TYPE.include?(Failure.unpack(alone).code)
  return hinted.message if Failure.unpack(hinted.message).code == "CHECK-UNKNOWN-NAME"
  return alone if hinted.kind == UNSURE or branches.void_at.some?

  hinted.message
end

# Whether the problem is inside a block of the value. With the hint such a problem may be false: a value in the block
# was not checked again (State.St.retried), or the hint gave the block a type that it need not have.
def in_block?(value: Ast.Expr, problem: String) -> Bool
  span = Failure.unpack(problem).span
  work = [AstWalk.Node.Expr(value)]
  at = 0
  while at < work.size
    case work[at]
      AstWalk.Node.Expr(Ast.Expr.BlockLit(block)) ->
        return true if block.span.start.offset < span.start.offset and span.stop.offset <= block.span.stop.offset
      _ ->
        for child in AstWalk.children(work[at])
          work = work.push(child)
        end
    end

    at += 1
  end

  false
end

# A return in a block whose result is not known yet gives it. An implicit one (final_branches) must have a value:
# CHECK-VOID-VALUE.
def return_inferred(cx: State.Cx, st: State.St, node: Ast.Return) -> Result[State.St]
  case node.value
    some(value) ->
      out = try State.expr_completion_if(cx, st, value, T.Type.Unknown, !node.implicit)
      return ok(out.st) if unsettled?(out)

      ok(out.st.with(result: State.Slot.Known(out.type)))
    none -> ok(st.with(result: State.Slot.Known(T.Type.Void)))
  end
end

# A return in a block that must give a Result of a type not known yet: the value must be a Result and gives the type.
def return_inferred_result(cx: State.Cx, st: State.St, node: Ast.Return) -> Result[State.St]
  case node.value
    some(value) ->
      out = try State.expr_completion(cx, st, value, T.Type.Unknown)
      try require_result(cx, out.st, out.type, Ast.expr_span(value))
      return ok(out.st) if unsettled?(out)

      ok(out.st.with(result: State.Slot.Known(out.type)))
    none -> error(State.mismatch(cx, st, T.Type.Result(T.Type.Var("T")), T.Type.Void, node.span))
  end
end

# While a block is probed, the value of an error(...) is a Result[Unknown], which says nothing about the result of the
# block: a later return or the last expression has to give it.
def unsettled?(out: State.Out) -> Bool = out.st.probe and settling?(out.type)

# CHECK-TYPE-MISMATCH, with the help that shows ok(...), unless the type is a Result.
def require_result(cx: State.Cx, st: State.St, type: T.Type, span: Source.Span) -> Result[Bool]
  return error(State.mismatch(cx, st, T.Type.Result(T.Type.Var("T")), type, span)) if !T.is?(type, "Result")

  ok(true)
end

def return_known(cx: State.Cx, st: State.St, node: Ast.Return, expected: T.Type) -> Result[State.St]
  case node.value
    some(value) ->
      return implicit_return(cx, st, node, value, expected) if node.implicit

      out = try State.expr_completion_if(cx, st, value, expected, T.is?(expected, "Void"))
      ok(out.st)
    none ->
      try State.ensure(cx, st, T.Type.Void, expected, node.span)
      ok(st)
  end
end

# The last expression of a def, which gives its value (Ast.Return.implicit). In a def whose result is an alias of
# Void, the value is dropped as the value of any statement is: the return gets the type Void at its id, which tells the
# lowering to lower it as the statement it is in a def written `Void`. A value of the wrong type is CHECK-TYPE-MISMATCH
# at the expression; one that gives no value at all (a Void call) is CHECK-MISSING-RETURN there, as when the def has
# no value on that path, since the user wrote a statement and not a value. In a block (final_branches) both are
# CHECK-TYPE-MISMATCH.
def implicit_return(
  cx: State.Cx,
  st: State.St,
  node: Ast.Return,
  value: Ast.Expr,
  expected: T.Type,
) -> Result[State.St]
  if T.is?(expected, "Void")
    done = try check_expression_statement(cx, st, Ast.ExprStmt(id: node.id, value: value, span: node.span))
    return ok(State.record_type(done, node.id, T.Type.Void))
  elsif st.capture.some?
    out = try State.expr_completion(cx, st, value, expected)
    return ok(out.st)
  end

  case State.expr(cx, st, value, expected)
    ok(out) -> ok(out.st)
    error(failure) ->
      case State.expr_completion(cx, st, value, T.Type.Unknown)
        ok(out) ->
          return error(failure) if !T.is?(out.type, "Void")

          type_name = T.to_text(expected)
          error(
            State.fail_help(
              cx,
              st,
              "CHECK-MISSING-RETURN",
              "the last statement gives no value, and the function must return #{type_name} on every path",
              node.span,
              "end the function with a value of type #{type_name}, or return one before this statement",
            ),
          )
        error(_) -> error(failure)
      end
  end
end

def check_if(cx: State.Cx, st: State.St, node: Ast.IfStmt) -> Result[State.St]
  return check_comptime_if(cx, st, node) if node.compile_time

  current = st
  for branch in node.branches
    condition = try State.expr(cx, current, branch.condition, T.Type.Bool)
    inner = try check_block(cx, State.enter(condition.st), branch.body)
    current = State.leave(inner, condition.st)
  end

  case node.else_body
    some(body) ->
      inner = try check_block(cx, State.enter(current), body)
      current = State.leave(inner, current)
    none -> current = current
  end

  ok(current)
end

# Only the branch that the conditions pick for the field of this copy is checked; the others are never lowered.
def check_comptime_if(cx: State.Cx, st: State.St, node: Ast.IfStmt) -> Result[State.St]
  if st.capture.some?
    return error(
      State.fail_help(
        cx,
        st,
        "CHECK-COMPTIME-PLACE",
        "comptime if cannot be inside a block or a lambda",
        node.span,
        "put the comptime if in the body of a comptime for",
      ),
    )
  end

  if cx.template
    bodies: List[Ast.Stmt] = []
    conditions: List[Ast.Expr] = []
    for branch in node.branches
      bodies = bodies.concat(branch.body)
      conditions = conditions.push(branch.condition)
    end

    return ok(Comptime.left_to_instances(st, bodies.concat(node.else_body.unwrap_or([])), conditions))
  end

  chosen = try Comptime.choose(cx, st, node)
  body: List[Ast.Stmt] = []
  if chosen >= 0 and chosen < node.branches.size
    body = node.branches[chosen].body
  elsif chosen >= 0
    body = node.else_body.unwrap!
  end

  inner = try check_block(cx, State.enter(st), body)
  done = State.leave(inner, st)
  ok(done.with(unrolled: done.unrolled.put(node.id, body)))
end

def check_while(cx: State.Cx, st: State.St, node: Ast.WhileStmt) -> Result[State.St]
  condition = try State.expr(cx, st, node.condition, T.Type.Bool)
  inner = try in_loop(cx, State.enter(condition.st), node.body)
  ok(State.leave(inner, condition.st))
end

def for_help(type: T.Type) -> String
  return "" if !T.is?(type, "String")

  "a String is not a list: for c in s.chars, or s.each_char do |c| ... end"
end

def check_for(cx: State.Cx, st: State.St, node: Ast.ForStmt) -> Result[State.St]
  return check_comptime_for(cx, st, node) if node.compile_time

  iterable = try State.expr(cx, st, node.iterable, T.Type.Unknown)
  type = iterable.type
  if !T.is?(type, "List") and !T.is?(type, "Set") and !T.is?(type, "Range") and !T.is?(type, "Bytes")
    return error(
      State.fail_maybe(
        cx,
        iterable.st,
        "CHECK-NOT-A-LIST",
        "\"for\" iterates over a list, a set, a range or a Bytes, found #{T.to_text(type)}",
        node.span,
        for_help(type),
      ),
    )
  end

  element = T.Type.Int
  if !T.is?(type, "Range") and !T.is?(type, "Bytes")
    element = T.item(type)
  end

  inner = try State.introduce_local(
    cx,
    State.enter(iterable.st),
    node.variable,
    element,
    node.span,
    true,
    State.Origin.ForVariable,
    node.variable_span,
    some(node.iterable),
  )

  inner = State.record_bound(inner, node.id, [element])
  inner = try in_loop(cx, inner, node.body)
  ok(State.leave(inner, iterable.st))
end

# A copy of the body for each field of the struct, with fresh ids after the program's, checked in a scope of its own
# with the loop name standing for that field (State.Cx.comptime). There is no loop at run time, so `break` and `next`
# cannot leave a copy (check_loop_control); the copies are recorded for the lowering (Comptime.expand).
def check_comptime_for(cx: State.Cx, st: State.St, node: Ast.ForStmt) -> Result[State.St]
  if st.capture.some?
    return error(
      State.fail_help(
        cx,
        st,
        "CHECK-COMPTIME-PLACE",
        "comptime for cannot be inside a block or a lambda",
        node.span,
        "put the comptime for in the body of the function",
      ),
    )
  end

  return ok(Comptime.left_to_instances(st, [Ast.Stmt.For(node)], [])) if cx.template

  iterated = try Comptime.owner(cx, st, node)
  owner = T.name(iterated)
  head = try State.expr(cx, st, node.iterable, T.Type.Unknown)
  current = head.st
  try State.reserve_local(cx, current, node.variable, node.variable_span)
  if cx.comptime_fields.has_key?(node.variable) or State.lookup(current, node.variable).some?
    message = "\"#{node.variable}\" is already visible; Agentica does not allow shadowing"
    help = "choose another name for the field of the loop"
    return error(State.fail_help(cx, current, "CHECK-SHADOWED-NAME", message, node.variable_span, help))
  end

  statements: List[Ast.Stmt] = []
  for field in Types.instance_fields(cx, iterated, cx.structs[owner])
    first = current.types.size
    if first < cx.copies_from
      first = cx.copies_from
    end

    copy = AstCopy.copy_body(node.body, first)
    current = try Comptime.spend(cx, current, copy.next_id - first)
    current = State.grow_types(current, copy.next_id)
    bound = State.ComptimeField(owner: owner, name: field.name, type: field.type)
    inside = cx.with(comptime_fields: cx.comptime_fields.put(node.variable, bound), quiet: false)
    done = check_block(inside, State.enter(current.with(loops: 0)), copy.body)
    return error(Comptime.in_copy(done.message, Ast.expr_span(node.iterable), owner, field.name)) if !done.ok?

    current = State.leave(done.unwrap!, current).with(loops: current.loops)
    if statements.empty?
      current = State.mirror(current, copy.ids)
    end

    for statement in copy.body
      statements = statements.push(statement)
    end
  end

  ok(current.with(unrolled: current.unrolled.put(node.id, statements)))
end

def in_loop(cx: State.Cx, st: State.St, body: List[Ast.Stmt]) -> Result[State.St]
  done = try check_block(cx, st.with(loops: st.loops + 1), body)
  ok(done.with(loops: st.loops))
end

def check_case(cx: State.Cx, st: State.St, node: Ast.CaseStmt) -> Result[State.St]
  start = Arms(covered: [], variants: [], literals: [], wildcard: false, valued: false, type: T.Type.Unknown)

  done = try case_arms(cx, st, node, start)
  ok(done.st)
end

def valued_arms(type: T.Type) -> Arms
  Arms(covered: [], variants: [], literals: [], wildcard: false, valued: true, type: type)
end

def case_arms(cx: State.Cx, st: State.St, node: Ast.CaseStmt, start: Arms) -> Result[CaseDone]
  value = try State.expr(cx, st, node.value, T.Type.Unknown)
  value_type = value.type
  names = variant_names(cx, value_type)
  current = value.st
  arms = start
  for arm in node.arms
    if exhausted?(arms, names)
      return error(State.fail(cx, current, "CHECK-UNREACHABLE-CASE-ARM", "case arm is unreachable", arm.span))
    end

    checked = try check_arm(cx, current, arm, value_type, arms, names)
    current = checked.st
    arms = checked.arms
  end

  if !arms.wildcard
    try check_exhaustive(cx, current, node, value_type, names, arms)
  end

  ok(CaseDone(st: current, type: arms.type))
end

# True when the arms so far match every value: a catch-all, or every variant of the enum.
def exhausted?(arms: Arms, names: Result[List[String]]) -> Bool
  arms.wildcard or (names.ok? and all_covered?(names.unwrap!, arms.covered))
end

# Each pattern of the arm is checked in order against what the arms before it (and the patterns before it in the arm)
# cover, so an unreachable or duplicate pattern of an or-pattern is reported at its own span. A guarded arm covers
# nothing: it may fail at run time, so it adds no variant, no literal and no catch-all to `arms`.
def check_arm(
  cx: State.Cx,
  st: State.St,
  arm: Ast.CaseArm,
  value_type: T.Type,
  arms: Arms,
  names: Result[List[String]],
) -> Result[ArmDone]
  patterns = Ast.alternatives(arm.pattern)
  several = patterns.size > 1
  if several and Ast.binds?(arm.pattern)
    return error(
      State.fail(
        cx,
        st,
        "CHECK-CASE-ARM-BINDING",
        "a case arm with several patterns cannot bind names",
        Ast.pattern_span(arm.pattern),
      ),
    )
  end

  current = State.enter(st)
  seen = arms
  for pattern in patterns
    span = arm.span
    if several
      span = Ast.pattern_span(pattern)
      if exhausted?(seen, names)
        return error(State.fail(cx, current, "CHECK-UNREACHABLE-CASE-ARM", "case pattern is unreachable", span))
      end
    end

    matched = try check_pattern(cx, current, pattern, value_type, seen, Spot(span: span, several: several))
    current = matched.st
    seen = matched.arms
  end

  body = try check_arm_body(cx, current, arm, arms)
  left = State.leave(body.st, st)
  return ok(ArmDone(st: left, arms: arms.with(type: body.type))) if guarded?(arm)

  ok(ArmDone(st: left, arms: seen.with(type: body.type)))
end

# One pattern at the top of an arm: its type, whether an earlier pattern already matches the same values (reported at
# the spot), and what it covers. A variant introduces its names in the scope of the arm.
def check_pattern(
  cx: State.Cx,
  st: State.St,
  pattern: Ast.Pattern,
  value_type: T.Type,
  arms: Arms,
  spot: Spot,
) -> Result[ArmDone]
  case pattern
    Ast.Pattern.Wildcard(_) -> ok(ArmDone(st: st, arms: arms.with(wildcard: true)))
    Ast.Pattern.Literal(literal) ->
      typed = try check_literal(cx, st, literal, value_type)
      float32 = T.is?(value_type, "Float32")
      if arms.literals.any? do |seen: Ast.LitValue| same_literal?(seen, literal.value, float32) end
        return error(duplicate(cx, typed, "literal", "case arm", spot))
      end

      ok(ArmDone(st: typed, arms: arms.with(literals: arms.literals.push(literal.value))))
    Ast.Pattern.Variant(variant) -> check_variant(cx, st, variant, value_type, arms, spot)
    # The parser makes an or-pattern only at the top of an arm, out of the other kinds.
    Ast.Pattern.Or(_) -> ok(ArmDone(st: st, arms: arms))
  end
end

# A literal pattern needs a primitive value of its own type (CHECK-PATTERN-TYPE), at the top of an arm or nested. The
# state has the type of the value recorded at the pattern: the lowering reads it for an integer pattern of a UInt64
# and a float pattern of a Float32.
def check_literal(cx: State.Cx, st: State.St, pattern: Ast.LiteralPattern, value_type: T.Type) -> Result[State.St]
  pattern_type = literal_type(pattern.value)
  message = "literal pattern has type #{T.to_text(pattern_type)}, but case value has type #{T.to_text(value_type)}"
  if T.error?(value_type) and T.is?(pattern_type, "String")
    # error("timeout") -> matched the text while the payload was a String.
    help = "the payload of error(...) is an Error: bind it and test its text, error(e) if e.message == ..."
    return error(State.fail_help(cx, st, "CHECK-PATTERN-TYPE", message, pattern.span, help))
  end

  if T.sized_int?(value_type) and T.is?(pattern_type, "Int")
    try narrow_pattern(cx, st, pattern, value_type)
    return ok(State.record_type(st, pattern.id, value_type))
  end

  float32 = T.is?(value_type, "Float32") and T.is?(pattern_type, "Float")
  if !float32 and (!Types.primitive?(value_type) or !T.same?(value_type, pattern_type))
    return error(State.fail(cx, st, "CHECK-PATTERN-TYPE", message, pattern.span))
  end

  case pattern.value
    Ast.LitValue.Real(number, text) if T.float_overflow?(value_type, number, text) ->
      error(State.fail(cx, st, "CHECK-FLOAT-RANGE", T.float_outside(value_type, text), pattern.span))
    _ if float32 -> ok(State.record_type(st, pattern.id, T.Type.Float32))
    _ -> ok(st)
  end
end

# An integer pattern of a case on a narrow integer type takes that type: CHECK-INT-RANGE when it does not hold it.
def narrow_pattern(cx: State.Cx, st: State.St, pattern: Ast.LiteralPattern, value_type: T.Type) -> Result[Bool]
  case pattern.value
    Ast.LitValue.Whole(value) if T.narrow_fits?(value_type, value) -> ok(true)
    Ast.LitValue.Whole(value) ->
      error(State.fail(cx, st, "CHECK-INT-RANGE", T.narrow_outside(value_type, "#{value}"), pattern.span))
    Ast.LitValue.Huge(digits) if T.uint64?(value_type) and T.uint64_digits_fit?(digits) -> ok(true)
    Ast.LitValue.Huge(digits) ->
      error(State.fail(cx, st, "CHECK-INT-RANGE", T.narrow_outside(value_type, digits), pattern.span))
    _ -> error(State.fail(cx, st, "CHECK-INTERNAL", "not an integer pattern", pattern.span))
  end
end

def check_variant(
  cx: State.Cx,
  st: State.St,
  pattern: Ast.VariantPattern,
  value_type: T.Type,
  arms: Arms,
  spot: Spot,
) -> Result[ArmDone]
  payload = payload_types(cx, pattern, value_type)
  return error(variant_mismatch(cx, st, pattern, value_type)) if !payload.ok?

  if arms.covered.any? do |name: String| name == pattern.variant_name end
    return error(duplicate(cx, st, "enum variant", "arm", spot))
  end

  bound = try bind_pattern(cx, st, pattern, payload.unwrap!)
  seen = arms.with(variants: arms.variants.push(pattern))
  # Only a pattern that cannot fail covers its variant: nothing but names and _ in the payload.
  return ok(ArmDone(st: bound, arms: seen)) if !irrefutable?(pattern)

  ok(ArmDone(st: bound, arms: seen.with(covered: arms.covered.push(pattern.variant_name))))
end

# CHECK-UNREACHABLE-CASE-ARM for a pattern that an earlier one already matches: "duplicate literal case arm" for an arm
# of one pattern, "duplicate literal pattern" for one of the patterns of an arm.
def duplicate(cx: State.Cx, st: State.St, kind: String, unit: String, spot: Spot) -> String
  noun = unit
  if spot.several
    noun = "pattern"
  end

  State.fail(cx, st, "CHECK-UNREACHABLE-CASE-ARM", "duplicate #{kind} #{noun}", spot.span)
end

def guarded?(arm: Ast.CaseArm) -> Bool = arm.guard.some?

# A pattern with no literal and no variant in its payload matches every value of its variant.
def irrefutable?(pattern: Ast.VariantPattern) -> Bool = pattern.slots.all? do |slot: Ast.Slot| !nested?(slot) end

def nested?(slot: Ast.Slot) -> Bool
  case slot
    Ast.Slot.Nested(_) -> true
    _ -> false
  end
end

# Checks the slots of a variant pattern against the payload types and introduces the names in the scope of the arm; a
# Void payload must be discarded with _. A nested pattern is checked against the type of its position.
def bind_pattern(cx: State.Cx, st: State.St, pattern: Ast.VariantPattern, types: List[T.Type]) -> Result[State.St]
  if pattern.slots.size != types.size
    return error(
      State.fail(
        cx,
        st,
        "CHECK-ARITY",
        "variant pattern expects #{types.size} binding(s), found #{pattern.slots.size}",
        pattern.span,
      ),
    )
  end

  current = State.record_bound(st, pattern.id, types)
  index = 0
  while index < types.size
    case pattern.slots[index]
      Ast.Slot.Bind(name, name_span) ->
        if T.is?(types[index], "Void")
          return error(
            State.fail(cx, current, "CHECK-VOID-TYPE", "a Void payload must be discarded with _", pattern.span),
          )
        end

        current = try State.introduce_local(
          cx,
          current,
          name,
          types[index],
          pattern.span,
          false,
          State.Origin.PatternBinding,
          name_span,
          none,
        )
      Ast.Slot.Skip -> current = current
      Ast.Slot.Nested(inner) -> current = try check_nested(cx, current, inner, types[index])
    end

    index += 1
  end

  ok(current)
end

# A pattern in a payload position of the given type: a literal of that type, or a variant of the enum it has.
def check_nested(cx: State.Cx, st: State.St, inner: Ast.Pattern, type: T.Type) -> Result[State.St]
  case inner
    Ast.Pattern.Literal(pattern) -> check_literal(cx, st, pattern, type)
    Ast.Pattern.Variant(pattern) ->
      payload = payload_types(cx, pattern, type)
      return error(variant_mismatch(cx, st, pattern, type)) if !payload.ok?

      bind_pattern(cx, st, pattern, payload.unwrap!)
    Ast.Pattern.Wildcard(_) -> ok(st)
    Ast.Pattern.Or(_) -> ok(st)
  end
end

# The guard, a Bool that may read the names of the pattern, then the body, in the scope of the arm that `bound` opened.
def check_arm_body(cx: State.Cx, bound: State.St, arm: Ast.CaseArm, arms: Arms) -> Result[Body]
  current = bound
  case arm.guard
    some(condition) ->
      checked = try State.expr(cx, bound, condition, T.Type.Bool)
      current = checked.st
    none -> current = bound
  end

  return check_arm_value(cx, current, arm, arms) if arms.valued

  done = try check_block(cx, current, arm.body)
  ok(Body(st: done, type: arms.type))
end

# The body of an arm of a case that gives a value: the statements before the last, then the last expression, which is
# checked against the type of the case. CHECK-CASE-ARM-VALUE when the arm does not end with an expression.
def check_arm_value(cx: State.Cx, st: State.St, arm: Ast.CaseArm, arms: Arms) -> Result[Body]
  last = arm.body.size - 1
  return error(arm_without_value(cx, st, arm.span)) if last < 0

  current = try check_leading(cx, st, arm.body)

  if arms.field.some?
    done = try built_value(cx, current, arm.body[last], arms.type, arms.field.unwrap!)
    return ok(Body(st: done, type: arms.type))
  end

  case arm.body[last]
    Ast.Stmt.Expression(node) ->
      out = try State.expr(cx, current, node.value, arms.type)
      type = arms.type
      if T.unknown?(type)
        type = out.type
      end

      ok(Body(st: out.st, type: type))
    _ -> error(arm_without_value(cx, current, statement_span(arm.body[last])))
  end
end

def arm_without_value(cx: State.Cx, st: State.St, span: Source.Span) -> String
  State.fail_help(
    cx,
    st,
    "CHECK-CASE-ARM-VALUE",
    "this arm must end with an expression, which is its value",
    span,
    "a case that gives a value ends every arm with the expression it gives; compute the value in a name first",
  )
end

# The payload types of a variant pattern: Ok and Err of a Result, Some and None of an Optional, or the variant of the
# enum the value has, with its type arguments filled in. An error when the pattern names another enum or no such
# variant.
def payload_types(cx: State.Cx, pattern: Ast.VariantPattern, value_type: T.Type) -> Result[List[T.Type]]
  payload_named(cx, pattern.enum_name, pattern.variant_name, value_type)
end

def payload_named(cx: State.Cx, enum_name: String, variant: String, value_type: T.Type) -> Result[List[T.Type]]
  case value_type
    T.Type.Result(item) if enum_name == "Result" and variant == "Ok" -> return ok([item])
    T.Type.Result(_) if enum_name == "Result" and variant == "Err" -> return ok([T.error_type()])
    T.Type.Optional(item) if enum_name == "Optional" and variant == "Some" -> return ok([item])
    T.Type.Optional(_) if enum_name == "Optional" and variant == "None" -> return ok([])
    T.Type.Enum(name, args) if enum_name == name ->
      definition = cx.enums.get(name)
      return variant_payload(definition.unwrap!, variant, args) if definition.some?

    _ -> return error("no such variant")
  end

  error("no such variant")
end

def variant_payload(definition: Model.EnumDef, variant_name: String, args: List[T.Type]) -> Result[List[T.Type]]
  substitutions: Map[String, T.Type] = {}
  index = 0
  while index < definition.parameters.size and index < args.size
    substitutions = substitutions.put(definition.parameters[index], args[index])
    index += 1
  end

  for variant in definition.variants
    return ok(Types.substitute_all(variant.payload, substitutions)) if variant.name == variant_name
  end

  error("no such variant")
end

def variant_mismatch(cx: State.Cx, st: State.St, pattern: Ast.VariantPattern, value_type: T.Type) -> String
  if cx.aliases.has_key?(pattern.enum_name)
    target = Types.alias_target_text(cx, st, pattern.enum_name)
    if target.ok?
      variant = "#{T.display_name(pattern.enum_name)}.#{pattern.variant_name}"
      underlying = "#{target.unwrap!}.#{pattern.variant_name}"
      return State.fail_help(
        cx,
        st,
        "CHECK-PATTERN-TYPE",
        "variant pattern \"#{variant}\" does not match #{T.to_text(value_type)}",
        pattern.span,
        "#{variant} names #{underlying}; match the underlying enum variant instead",
      )
    end
  end

  if T.is?(value_type, "Enum") and pattern.enum_name == T.name(value_type)
    return State.fail(
      cx,
      st,
      "CHECK-UNKNOWN-VARIANT",
      "enum \"#{T.written_type(pattern.enum_name)}\" has no variant \"#{pattern.variant_name}\"",
      pattern.span,
    )
  end

  variant = pattern_text(pattern)
  message = "variant pattern \"#{variant}\" does not match #{T.to_text(value_type)}"
  # The Result arms on an Optional (m.get(k) and s.index_of(part) gave a Result before 0.18) and the other way round.
  help = ""
  if T.is?(value_type, "Optional") and pattern.enum_name == "Result"
    help = "match an Optional with some(x) and none"
  elsif T.is?(value_type, "Result") and pattern.enum_name == "Optional"
    help = "match a Result with ok(x) and error(e)"
  end

  return State.fail_help(cx, st, "CHECK-PATTERN-TYPE", message, pattern.span, help) if help != ""

  State.fail(cx, st, "CHECK-PATTERN-TYPE", message, pattern.span)
end

# A variant pattern as the program writes it: some(...), none, ok(...) and error(...) for the builtin enums,
# Enum.Variant for the others.
def pattern_text(pattern: Ast.VariantPattern) -> String
  case pattern.enum_name + "." + pattern.variant_name
    "Optional.Some" -> "some(...)"
    "Optional.None" -> "none"
    "Result.Ok" -> "ok(...)"
    "Result.Err" -> "error(...)"
    _ -> "#{T.written_type(pattern.enum_name)}.#{pattern.variant_name}"
  end
end

# The variant names a case on this type must cover: Ok and Err for a Result, Some and None for an Optional, the
# variants of an enum; an error for any other type.
def variant_names(cx: State.Cx, value_type: T.Type) -> Result[List[String]]
  if T.is?(value_type, "Result")
    return ok(["Ok", "Err"])
  elsif T.is?(value_type, "Optional")
    return ok(["Some", "None"])
  elsif T.is?(value_type, "Enum")
    definition = cx.enums.get(T.name(value_type))
    return ok(definition.unwrap!.variants.map do |variant: Model.Variant| variant.name end) if definition.some?
  end

  error("not an enum")
end

def all_covered?(names: List[String], covered: List[String]) -> Bool
  names.all? do |name: String| covered.any? do |seen: String| seen == name end end
end

def check_exhaustive(
  cx: State.Cx,
  st: State.St,
  node: Ast.CaseStmt,
  value_type: T.Type,
  names: Result[List[String]],
  arms: Arms,
) -> Result[Bool]
  if !names.ok?
    return error(
      State.fail(cx, st, "CHECK-NON-EXHAUSTIVE-CASE", "case on a non-enum value requires a final _ arm", node.span),
    )
  end

  rows = arms.variants.map do |pattern: Ast.VariantPattern| [Ast.Slot.Nested(Ast.Pattern.Variant(pattern))] end
  if !all_covered?(names.unwrap!, arms.covered) and !covers?(cx, rows, [value_type])
    return error(
      State.fail(
        cx,
        st,
        "CHECK-NON-EXHAUSTIVE-CASE",
        "case must cover every variant of #{T.to_text(value_type)} or include _",
        node.span,
      ),
    )
  end

  ok(true)
end

# Whether the rows of patterns match every tuple of values of `types` (one slot per type), as Maranget's usefulness
# check does: a column of a type with variants is split by variant, each variant's payload becoming new columns; any
# other column (a literal, a name, `_`) keeps only the rows that match anything there. A literal never covers its type.
def covers?(cx: State.Cx, rows: List[List[Ast.Slot]], types: List[T.Type]) -> Bool
  return rows.size > 0 if types.size == 0

  first = types[0]
  rest = types.drop(1)
  names = variant_names(cx, first)
  heads = rows.map { |row: List[Ast.Slot]| head_name(row[0]) }
  # A column that does not name every variant of its type is covered only where the rows with any value there cover
  # the rest (Maranget's default matrix), so one recursion decides it; splitting by every variant would be exponential
  # in the columns.
  if !names.ok? or !names.unwrap!.all? { |name: String| heads.include?(name) }
    left = rows.select { |row: List[Ast.Slot]| any_value?(row[0]) }
    return covers?(cx, left.map { |row: List[Ast.Slot]| row.drop(1) }, rest)
  end

  names.unwrap!.all? do |name: String|
    payload = payload_of(cx, first, name)
    payload.ok? and covers?(cx, split(rows, name, payload.unwrap!.size), payload.unwrap!.concat(rest))
  end
end

# The rows of `covers?` that match the variant `name`, with its payload's `size` slots in place of the first slot.
def split(rows: List[List[Ast.Slot]], name: String, size: Int) -> List[List[Ast.Slot]]
  found: List[List[Ast.Slot]] = []
  for row in rows
    case variant_of(row[0])
      some(pattern) ->
        if pattern.variant_name == name
          found = found.push(pattern.slots.concat(row.drop(1)))
        end

      none ->
        if any_value?(row[0])
          skips: List[Ast.Slot] = (0...size).map { |_: Int| Ast.Slot.Skip }
          found = found.push(skips.concat(row.drop(1)))
        end
    end
  end

  found
end

# The variant a slot names, or "".
def head_name(slot: Ast.Slot) -> String
  case variant_of(slot)
    some(pattern) -> pattern.variant_name
    none -> ""
  end
end

def variant_of(slot: Ast.Slot) -> Optional[Ast.VariantPattern]
  case slot
    Ast.Slot.Nested(Ast.Pattern.Variant(pattern)) -> some(pattern)
    _ -> none
  end
end

# Whether a slot matches any value: a name, `_`, or a nested `_`.
def any_value?(slot: Ast.Slot) -> Bool
  case slot
    Ast.Slot.Bind(_, _) -> true
    Ast.Slot.Skip -> true
    Ast.Slot.Nested(Ast.Pattern.Wildcard(_)) -> true
    _ -> false
  end
end

# The payload types of the variant `name` of `value_type` (a Result, an Optional or an enum).
def payload_of(cx: State.Cx, value_type: T.Type, name: String) -> Result[List[T.Type]]
  enum_name = T.name(value_type)
  if T.is?(value_type, "Result")
    enum_name = "Result"
  elsif T.is?(value_type, "Optional")
    enum_name = "Optional"
  end

  payload_named(cx, enum_name, name, value_type)
end

# The type of a literal.
def literal_type(value: Ast.LitValue) -> T.Type
  case value
    Ast.LitValue.Whole(_) -> T.Type.Int
    Ast.LitValue.Huge(_) -> T.Type.Int
    Ast.LitValue.Real(_, _) -> T.Type.Float
    Ast.LitValue.Text(_) -> T.Type.String
    Ast.LitValue.Flag(_) -> T.Type.Bool
    Ast.LitValue.Nothing -> T.Type.Nil
  end
end

# equal? on literals: a float matches on its bits, so 0.0 and -0.0 differ; in a case on a Float32, on the bits of the
# Float32 it gives.
def same_literal?(a: Ast.LitValue, b: Ast.LitValue, float32: Bool) -> Bool
  case a
    Ast.LitValue.Whole(x) -> whole_is?(b, x)
    Ast.LitValue.Huge(x) -> huge_is?(b, x)
    Ast.LitValue.Real(x, text) -> real_is?(b, x, text, float32)
    Ast.LitValue.Text(x) -> text_is?(b, x)
    Ast.LitValue.Flag(x) -> flag_is?(b, x)
    Ast.LitValue.Nothing -> nothing?(b)
  end
end

def whole_is?(b: Ast.LitValue, x: Int) -> Bool
  case b
    Ast.LitValue.Whole(y) -> x == y
    _ -> false
  end
end

def huge_is?(b: Ast.LitValue, x: String) -> Bool
  case b
    Ast.LitValue.Huge(y) -> x == y
    _ -> false
  end
end

def real_is?(b: Ast.LitValue, x: Float, text: String, float32: Bool) -> Bool
  case b
    Ast.LitValue.Real(y, other) if float32 -> same_float32?(x, text, y, other)
    Ast.LitValue.Real(y, _) -> Float.to_bits(x) == Float.to_bits(y)
    _ -> false
  end
end

# Two float literals that give one Float32; when the bits of one cannot be told from its Float, only the same text.
def same_float32?(x: Float, text: String, y: Float, other: String) -> Bool
  a = T.float32_bits(x, text)
  b = T.float32_bits(y, other)
  return a == b if a.some? and b.some?

  text == other
end

def text_is?(b: Ast.LitValue, x: String) -> Bool
  case b
    Ast.LitValue.Text(y) -> x == y
    _ -> false
  end
end

def flag_is?(b: Ast.LitValue, x: Bool) -> Bool
  case b
    Ast.LitValue.Flag(y) -> x == y
    _ -> false
  end
end

def nothing?(b: Ast.LitValue) -> Bool
  case b
    Ast.LitValue.Nothing -> true
    _ -> false
  end
end

# Whether the context gives the type of every parameter.
def contextual?(known: Optional[List[T.Type]]) -> Bool = known.some? and !known.unwrap!.any?(&T.unknown?)

def block_parameter_types(
  cx: State.Cx,
  st: State.St,
  block: Ast.BlockLit,
  known: Optional[List[T.Type]],
) -> Result[List[T.Type]]
  case known
    some(types) ->
      if types.size != block.params.size
        return error(
          State.fail(
            cx,
            st,
            "CHECK-ARITY",
            "this #{block_noun(block)} takes #{types.size} parameter(s), found #{block.params.size}",
            block.span,
          ),
        )
      end

    none -> known = known
  end

  out: List[T.Type] = []
  index = 0
  while index < block.params.size
    out = out.push(try block_parameter_type(cx, st, block, block.params[index], known, index))
    index += 1
  end

  ok(out)
end

# The type of one block parameter: the annotation and the context agree, or one of them gives it.
def block_parameter_type(
  cx: State.Cx,
  st: State.St,
  block: Ast.BlockLit,
  param: Ast.BlockParam,
  known: Optional[List[T.Type]],
  index: Int,
) -> Result[T.Type]
  annotated = T.Type.Unknown
  case param.type
    some(annotation) -> annotated = try Types.resolve_type(cx, st, annotation, false)
    none -> annotated = annotated
  end

  context = T.Type.Unknown
  case known
    some(types) -> context = types[index]
    none -> context = context
  end

  if !T.unknown?(annotated) and !T.unknown?(context)
    return error(State.mismatch(cx, st, context, annotated, param.span)) if !T.same?(annotated, context)

    return ok(context)
  elsif !T.unknown?(annotated)
    return ok(annotated)
  elsif !T.unknown?(context)
    return ok(context)
  end

  inferred(cx, st, block, param)
end

# The type of a parameter that has neither an annotation nor a type from the context: the one type its uses in the
# body leave (Infer), else CHECK-BLOCK-TYPE with the annotation to write.
def inferred(cx: State.Cx, st: State.St, block: Ast.BlockLit, param: Ast.BlockParam) -> Result[T.Type]
  noun = block_noun(block)
  message = "the type of #{noun} parameter \"#{param.name}\" is not known here"
  help = block_type_help(block, param.name)
  case Infer.param_type(cx, st, block.body, param.name)
    Infer.Guess.Found(type) -> return ok(type)
    Infer.Guess.Open -> message = message
    Infer.Guess.Several(types) ->
      names = shown_names(types)
      if names.size > 0
        message += ": its uses allow #{spoken(names, types.size, "or", "other types")}"
        help = annotation_help(block, param.name, names)
      end

    # No type list: the types that each use allowed (a field name alone allows many records) are not the one to write.
    Infer.Guess.Conflict -> message = "the uses of #{noun} parameter \"#{param.name}\" need different types"
  end

  error(State.fail_help(cx, st, "CHECK-BLOCK-TYPE", message, param.span, help))
end

# The most types a message lists.
def shown_limit() -> Int = 4

# The names a message shows for the types, at most shown_limit: a builtin record of a std-only family by the alias
# its std module re-exports it under (HttpWire.Request is HTTP.Request), and not at all when it has none
# (HttpWire.Chunk): a use counts such a record, so that its set stays complete, but a program cannot write it.
def shown_names(types: List[T.Type]) -> List[String]
  out: List[String] = []
  for type in types
    name = shown_name(type)
    if name != "" and out.size < shown_limit()
      out = out.push(name)
    end
  end

  out
end

def shown_name(type: T.Type) -> String
  return T.to_text(type) if !T.is?(type, "Struct")

  name = T.name(type)
  parts = name.split(".")
  return T.to_text(type) if parts.size != 2 or !Builtins.STD_ONLY.has_key?(parts[0])

  T.REEXPORTED_TYPES.get(name, "")
end

# The names as words: "Int, Float or String". When `total` types stand behind them (some hidden or past the limit),
# `rest` ends the list instead: "Person or other types".
def spoken(names: List[String], total: Int, last: String, rest: String) -> String
  shown = names
  if total > names.size
    shown = names.push(rest)
  end

  text = shown[0]
  index = 1
  while index < shown.size
    joiner = ", "
    if index == shown.size - 1
      joiner = " #{last} "
    end

    text += joiner + shown[index]
    index += 1
  end

  text
end

# The help that shows the parameter annotated with each type.
def annotation_help(block: Ast.BlockLit, name: String, types: List[String]) -> String
  forms = types.map do |type: String| annotated_form(block, name, type) end
  "annotate it, as in #{forms.join(" or ")}"
end

def annotated_form(block: Ast.BlockLit, name: String, type: String) -> String
  return "->(#{name}: #{type}) { ... }" if block.lambda

  "do |#{name}: #{type}| ... end"
end

# What the source calls the block literal: "lambda" for ->(x) { ... }, "block" for do |x| ... end.
def block_noun(block: Ast.BlockLit) -> String
  return "lambda" if block.lambda

  "block"
end

# The help of CHECK-BLOCK-TYPE: annotate the parameter, or for a lambda give it an Fn type where it is kept.
def block_type_help(block: Ast.BlockLit, name: String) -> String
  return "annotate it, as in ->(#{name}: Int) { ... }, or give the variable an Fn type" if block.lambda

  "annotate it, as in do |#{name}: Int| ... end"
end

# The statements of a block: all but the last are statements; the last one, an expression, is the value of the block.
# The type in the result is Unknown when the last statement gives no value.
def block_statements(cx: State.Cx, st: State.St, statements: List[Ast.Stmt]) -> Result[State.Out]
  return ok(State.Out(st: st, type: T.Type.Unknown)) if statements.size == 0

  current = st
  index = 0
  while index < statements.size - 1
    current = try check_statement(cx, current, statements[index])
    try check_reachable(cx, current, statements, index)
    index += 1
  end

  final = statements[statements.size - 1]
  case final
    Ast.Stmt.Expression(node) -> final_expression(cx, current, node.value)
    Ast.Stmt.Case(node) -> final_branches(cx, current, node.id, final)
    Ast.Stmt.If(node) -> final_branches(cx, current, node.id, final)
    _ -> final_statement(cx, current, final)
  end
end

def final_statement(cx: State.Cx, st: State.St, statement: Ast.Stmt) -> Result[State.Out]
  done = try check_statement(cx, st, statement)
  ok(State.Out(st: done, type: T.Type.Unknown))
end

# An `if` or a `case` on the last line of a block. Where every path ends with an expression or a `return`, each branch
# gives the value of the block, as the last expression of a def's branch does (Ast.tail_returns), and the type is
# recorded for the node `id`, which is how lowering knows. A block that may be Void is Void when a branch is
# (Slot.Open). Elsewhere it is a statement.
def final_branches(cx: State.Cx, st: State.St, id: Int, statement: Ast.Stmt) -> Result[State.Out]
  tail = Ast.tail_returns([statement], true)
  valued = Flow.block_returns?(tail) and !Flow.block_returns?([statement])
  inside = st
  if !value_required?(st)
    valued = valued and !void?(st)
    if valued
      inside = st.with(result: State.Slot.Open(State.Branches()))
    else
      tail = [statement]
    end
  end

  done = try branch_checked(check_statement(cx, inside, tail[0]), st, statement)
  return ok(State.Out(st: done, type: T.Type.Unknown)) if !valued

  case done.result
    State.Slot.Open(branches) ->
      closed = done.with(result: State.Slot.Infer)
      type = try branch_checked(open_type(cx, closed, branches), st, statement)
      branch_value(closed, id, type)
    _ -> branch_value(done, id, block_result(done.result, T.Type.Unknown))
  end
end

# What the check of a last `if` or `case` gave; a problem gets the help of unused_branch and keeps its kind (UNSURE).
def branch_checked[T](checked: Result[T], st: State.St, statement: Ast.Stmt) -> Result[T]
  case checked
    ok(_) -> checked
    error(problem) -> error(problem.with(message: unused_branch(st, problem.message, statement)))
  end
end

# The end of a last `if` or `case` that gave `type`: a statement when that is Void.
def branch_value(st: State.St, id: Int, type: T.Type) -> Result[State.Out]
  return ok(State.Out(st: st, type: T.Type.Unknown)) if T.is?(type, "Void") or T.unknown?(type)

  ok(State.Out(st: State.record_type(st, id, type), type: type))
end

# The type that the branches of a block that may be Void give it, Void when one of them gives nothing.
def open_type(cx: State.Cx, st: State.St, branches: State.Branches) -> Result[T.Type]
  if branches.void_at.some?
    try drop_values(cx, st, branches)
    return ok(T.Type.Void)
  end

  case branches.clash
    some(problem) -> error(with_drop_help(problem))
    none -> ok(branches.type)
  end
end

# The help of branches of two types also says how a block that wants no value drops them.
def with_drop_help(problem: String) -> String
  found = Failure.unpack(problem)
  drop = "to give the block no value, end a branch with _ = value"
  case found.help
    Diag.Help.Hint(text) -> drop = "#{text}; or, #{drop}"
    Diag.Help.NoHelp -> drop = drop
  end

  Failure.pack(found.with(help: Diag.Help.Hint(drop)))
end

# The last expressions of the branches of a Void block are dropped, as the values of statements are.
def drop_values(cx: State.Cx, st: State.St, branches: State.Branches) -> Result[Void]
  for given in branches.values
    try Unused.check_unused_value(cx, st, given.value, given.type)
  end

  ok()
end

# Whether the block being checked must give a value: its result is known and not Void, it is a Result of a type not
# known yet, or its call refuses a block with none.
def value_required?(st: State.St) -> Bool
  case st.result
    State.Slot.Known(type) -> !T.is?(type, "Void")
    State.Slot.InferResult -> true
    State.Slot.Infer -> st.capture.some? and st.capture.unwrap!.required
    State.Slot.Open(_) -> false
  end
end

def void?(st: State.St) -> Bool
  case st.result
    State.Slot.Known(type) -> T.is?(type, "Void")
    _ -> false
  end
end

def final_expression(cx: State.Cx, st: State.St, value: Ast.Expr) -> Result[State.Out]
  case st.result
    State.Slot.Infer -> State.expr_completion(cx, st, value, T.Type.Unknown)
    State.Slot.InferResult -> final_inferred_result(cx, st, value)
    State.Slot.Known(expected) -> final_known(cx, st, value, expected)
    State.Slot.Open(_) -> State.expr_completion(cx, st, value, T.Type.Unknown)
  end
end

# The problem of a last `if` or `case` of a block: when a value is dropped at the end of a branch, the help says what
# would make it the value of the block. A block that is Void (List.each) has none, and a dropped Result keeps its help,
# which is about the lost error.
def unused_branch(st: State.St, problem: String, statement: Ast.Stmt) -> String
  found = Failure.unpack(problem)
  return problem if found.code != "CHECK-UNUSED-VALUE" or void?(st)
  return problem if !Flow.last_values([statement]).include?(found.span)

  help = "a last if with an else, or a last case, gives the value of the block when every branch ends with a value"
  Failure.pack(found.with(help: Diag.Help.Hint(help)))
end

# The last expression of a block that must give a Result of a type not known yet: a Void value reaches the check, so
# it gets the help that shows ok(...), and a Result gives the type.
def final_inferred_result(cx: State.Cx, st: State.St, value: Ast.Expr) -> Result[State.Out]
  out = try State.expr_completion(cx, st, value, T.Type.Unknown)
  try require_result(cx, out.st, out.type, Ast.expr_span(value))
  ok(out)
end

def final_known(cx: State.Cx, st: State.St, value: Ast.Expr, expected: T.Type) -> Result[State.Out]
  if T.is?(expected, "Void")
    out = try State.expr_completion(cx, st, value, T.Type.Unknown)
    try Unused.check_unused_value(cx, out.st, value, out.type)
    return ok(State.Out(st: out.st, type: T.Type.Unknown))
  end

  State.expr_completion_if(cx, st, value, expected, T.is?(expected, "Result"))
end

# The result type of a block: the one it was given or a return gave, else the type of its last expression, else Void.
def block_result(slot: State.Slot, last: T.Type) -> T.Type
  case slot
    State.Slot.Known(type) -> type
    State.Slot.Infer -> infer_result(last)
    State.Slot.InferResult -> infer_result(last)
    State.Slot.Open(_) -> infer_result(last)
  end
end

def infer_result(last: T.Type) -> T.Type
  return T.Type.Void if T.unknown?(last)

  last
end

# The text of a function's signature in the diagnostics: name(param: Type, ...) -> Result.
def signature_text(node: Ast.FunctionDecl, signature: State.Signature) -> String
  parts: List[String] = []
  index = 0
  while index < node.params.size
    parts = parts.push("#{node.params[index].name}: #{T.to_text(signature.params[index])}")
    index += 1
  end

  "#{T.display_name(node.name)}(#{parts.join(", ")}) -> #{T.to_text(signature.result)}"
end

def statement_span(statement: Ast.Stmt) -> Source.Span
  case statement
    Ast.Stmt.Binding(node) -> node.span
    Ast.Stmt.Return(node) -> node.span
    Ast.Stmt.Expression(node) -> node.span
    Ast.Stmt.If(node) -> node.span
    Ast.Stmt.While(node) -> node.span
    Ast.Stmt.For(node) -> node.span
    Ast.Stmt.Control(node) -> node.span
    Ast.Stmt.Case(node) -> node.span
  end
end

# Whether the function is declared in an extern block.
def extern?(node: Ast.FunctionDecl) -> Bool = node.native.some? or node.host.some?

# One copy of a `T.build` block for `field`: every statement but the last, then the last as the value (built_value),
# which is the field's type (or a list or map literal that takes it) or a Result of it, in every branch alike.
def built_field(
  cx: State.Cx,
  st: State.St,
  statements: List[Ast.Stmt],
  field: Model.Named,
  span: Source.Span,
) -> Result[BuiltCopy]
  body = try Comptime.tail_value(cx, st, statements)
  return error(no_value(cx, st, field, span)) if body.empty?

  last = body[body.size - 1]
  done = try check_leading(cx, st, body)
  # The value is the field's type, as in a construction, or else a Result of it; the checker keeps nothing of a
  # failed try, so the second one starts from the same state.
  plain = built_value(cx, done, last, field.type, field)
  if plain.ok?
    return ok(BuiltCopy(st: plain.unwrap!, field: State.BuiltField(name: field.name, body: body, result: false)))
  end

  return error(plain.message) if T.is?(field.type, "Result")

  wrapped = built_value(cx, done, last, T.Type.Result(field.type), field)
  if !wrapped.ok?
    case last
      Ast.Stmt.Expression(node) ->
        # A value that is a Result is reported against Result[F], so the problem inside it shows.
        alone = State.expr(cx, done, node.value, T.Type.Unknown)
        return error(wrapped.message) if alone.ok? and T.is?(alone.unwrap!.type, "Result")
      _ ->
        # Branches that mix F and Result[F] fail both ways; the later failure is the branch that differs.
        return error(wrapped.message) if offset(wrapped.message) > offset(plain.message)
    end

    return error(plain.message)
  end

  ok(BuiltCopy(st: wrapped.unwrap!, field: State.BuiltField(name: field.name, body: body, result: true)))
end

# The value at the end of a `T.build` copy, or of a branch in it, checked against `expected`: an expression, or a
# `case` or an `if` with `else` whose every branch ends with such a value. Anything else (a `return`, a `comptime if`
# inside a branch) is CHECK-TYPE-MISMATCH there.
def built_value(
  cx: State.Cx,
  st: State.St,
  statement: Ast.Stmt,
  expected: T.Type,
  field: Model.Named,
) -> Result[State.St]
  case statement
    Ast.Stmt.Expression(node) ->
      out = try State.expr(cx, st, node.value, expected)
      ok(out.st)
    Ast.Stmt.Case(node) ->
      done = try case_arms(cx, st, node, valued_arms(expected).with(field: some(field)))
      ok(done.st)
    Ast.Stmt.If(node) if !node.compile_time and node.else_body.some? ->
      current = st
      for branch in node.branches
        condition = try State.expr(cx, current, branch.condition, T.Type.Bool)
        inner = try built_branch(cx, State.enter(condition.st), branch.body, expected, field, branch.span)
        current = State.leave(inner, condition.st)
      end

      inner = try built_branch(cx, State.enter(current), node.else_body.unwrap!, expected, field, node.span)
      ok(State.leave(inner, current))
    _ -> error(no_value(cx, st, field, statement_span(statement)))
  end
end

def built_branch(
  cx: State.Cx,
  st: State.St,
  body: List[Ast.Stmt],
  expected: T.Type,
  field: Model.Named,
  span: Source.Span,
) -> Result[State.St]
  return error(no_value(cx, st, field, span)) if body.empty?

  done = try check_leading(cx, st, body)
  built_value(cx, done, body[body.size - 1], expected, field)
end

# The statements before the last, each followed by the check that the next one can run.
def check_leading(cx: State.Cx, st: State.St, body: List[Ast.Stmt]) -> Result[State.St]
  current = st
  index = 0
  while index < body.size - 1
    current = try check_statement(cx, current, body[index])
    try check_reachable(cx, current, body, index)
    index += 1
  end

  ok(current)
end

def no_value(cx: State.Cx, st: State.St, field: Model.Named, at: Source.Span) -> String
  message = "the block of T.build gives no value for field \"#{field.name}\" of type #{T.to_text(field.type)}"
  help = "end the block with a value of the field's type or a Result of it"
  State.fail_help(cx, st, "CHECK-TYPE-MISMATCH", message, at, help)
end

def offset(problem: String) -> Int = Failure.unpack(problem).span.start.offset

# CHECK-PRIVATE-FIELD at the head of a `T.build` of a struct with private fields that this module may not name, as for
# a construction.
def buildable(cx: State.Cx, st: State.St, owner: T.Type, head: Source.Span) -> Result[Void]
  return error(State.not_constructible(cx, st, T.name(owner), head)) if Builtins.SEALED.include?(T.name(owner))

  hidden = State.private_fields(cx, T.name(owner))
  return error(State.private_field(cx, st, T.name(owner), hidden[0], head)) if hidden.size > 0

  ok()
end
