## `comptime for field in Type.members` and `comptime if` (docs/grammar/06-semantics.md): the head a loop accepts, the
## note a problem in a copy of its body gets, the branch a `comptime if` takes, and the expansion that puts the checked
## copies and branches in place of each form for the lowering. check_stmt.agc copies and checks the body once per field
## (AstCopy.copy_body, with ids after the program's) and checks only the branch that `choose` picks.

import Diag from "../diagnostics/diagnostic"
import Failure from "../diagnostics/problem"
import Linker from "../modules/linker"
import Ast from "../syntax/ast"
import Source from "../syntax/source"
import Walk from "../syntax/ast_walk"
import T from "../syntax/types"
import CheckTypes from "check_types"
import State from "check_state"

TYPE_TESTS = ["struct?", "optional?", "list?"]

## How many nodes a function of the program may expand to: the nodes of its comptime copies (of a `comptime for` body
## or a `T.build` block) and of every template instance it reaches, through other instances too, each counted once
## with its own copies. Nested loops and templates that call templates multiply them. Each function has its own count,
## so the answer for a module never depends on another or on the order of the checks.
BUDGET = 250000

## How many instances a function of the program may reach: a template that calls itself with other types
## (spread(some(value)) and spread([value])) would ask for new ones without end.
INSTANCES = 1000

## The struct type whose fields the loop iterates: the head is `S.members` with S a struct or a builtin record, or a
## type parameter of a template bound to one (Cx.bound_types, with its type arguments). Anything else is
## CHECK-COMPTIME-ITERABLE at the head.
def owner(cx: State.Cx, st: State.St, node: Ast.ForStmt) -> Result[T.Type]
  found = members_of(cx, node.iterable)
  return ok(found.unwrap!) if found.some? and !cx.structs[T.name(found.unwrap!)].empty?

  if found.some?
    return error(
      State.fail_help(
        cx,
        st,
        "CHECK-COMPTIME-ITERABLE",
        "#{T.display_name(T.name(found.unwrap!))} has no fields, so the body would never be checked",
        Ast.expr_span(node.iterable),
        "loop over a struct with fields, or remove the loop",
      ),
    )
  end

  error(
    State.fail_help(
      cx,
      st,
      "CHECK-COMPTIME-ITERABLE",
      "comptime for iterates over the fields of a struct",
      Ast.expr_span(node.iterable),
      "write the struct's members: comptime for field in User.members",
    ),
  )
end

## The type parameter among `params` whose fields the `comptime for` loops over (`T.members`), if any.
def head_parameter(node: Ast.ForStmt, params: List[String]) -> Optional[String]
  return none if !node.compile_time

  case node.iterable
    Ast.Expr.FieldAccess(access) ->
      case access.target
        Ast.Expr.TypeName(name) if params.include?(name.name) -> some(name.name)
        _ -> none
      end

    _ -> none
  end
end

## The state after a comptime form of a template's own body, which is left to the instances: the names it reads count
## as read, so a local that only a comptime body uses is no unused variable.
def left_to_instances(st: State.St, statements: List[Ast.Stmt], conditions: List[Ast.Expr]) -> State.St
  current = st
  work = statements.map do |stmt: Ast.Stmt| Walk.Node.Stmt(stmt) end
  work = work.concat(conditions.map do |expr: Ast.Expr| Walk.Node.Expr(expr) end)
  at = 0
  while at < work.size
    node = work[at]
    at += 1
    binding = case node
      Walk.Node.Expr(Ast.Expr.Name(name)) -> State.lookup(current, name.name)
      _ -> none
    end

    if binding.some?
      current = State.read(current, binding.unwrap!)
    end

    work = work.concat(Walk.children(node))
  end

  current
end

## The state after a comptime copy of `nodes` nodes, or CHECK-EXPANSION-LIMIT past BUDGET. In a function of the
## program the copy counts at once; in an instance it waits until the instance is checked (`charge_copies`), and must
## fit beside the most that a function reaching it has spent (St.most).
def spend(cx: State.Cx, st: State.St, nodes: Int) -> Result[State.St]
  # Code outside the functions and constants of the program (as a field default) is no root and makes no copies.
  if cx.holder == ""
    return ok(st) if !st.charges.has_key?(st.root)

    charge = st.charges[st.root]
    return over(cx, st, st.root) if charge.nodes + nodes > BUDGET

    return ok(st.with(charges: st.charges.put(st.root, charge.with(nodes: charge.nodes + nodes))))
  end

  return over(cx, st, most_spent(st, cx.holder)) if st.most + st.expansions + nodes > BUDGET

  ok(st.with(expansions: st.expansions + nodes))
end

## The state at the start of the check of the instance `name`: St.most is the most that a function reaching it spent.
def start_instance(st: State.St, name: String) -> State.St
  most = 0
  for root in st.reaches[name].roots
    if st.charges[root].nodes > most
      most = st.charges[root].nodes
    end
  end

  st.with(expansions: 0, most: most)
end

## The state after the code being checked asked for the instance `name`, new or known: each function that reaches the
## code reaches the instance and, once each, every instance that one asks for.
def ask(cx: State.Cx, st: State.St, name: String) -> Result[State.St]
  return ok(st) if cx.holder == "" and !st.charges.has_key?(st.root)
  return reach(cx, st, st.root, name) if cx.holder == ""

  holder = st.reaches[cx.holder]
  current = st
  if !holder.asks.include?(name)
    current = current.with(reaches: current.reaches.put(cx.holder, holder.with(asks: holder.asks.push(name))))
  end

  for root in holder.roots
    current = try reach(cx, current, root, name)
    if current.charges[root].nodes > current.most
      current = current.with(most: current.charges[root].nodes)
    end
  end

  ok(current)
end

## The state after the checked comptime copies of the instance `name` (st.expansions nodes) were added to its size and
## to each function that reaches it.
def charge_copies(cx: State.Cx, st: State.St, name: String) -> Result[State.St]
  found = st.reaches[name]
  current = st.with(reaches: st.reaches.put(name, found.with(size: found.size + st.expansions)))
  for root in found.roots
    charge = current.charges[root]
    return over(cx, current, root) if charge.nodes + st.expansions > BUDGET

    current = current.with(charges: current.charges.put(root, charge.with(nodes: charge.nodes + st.expansions)))
  end

  ok(current)
end

## The state after the function `root` reached the instance `name` and what it asks for, each instance once, or
## CHECK-EXPANSION-LIMIT past BUDGET or INSTANCES.
def reach(cx: State.Cx, st: State.St, root: String, name: String) -> Result[State.St]
  current = st
  charge = st.charges[root]
  work = [name]
  while !work.empty?
    next_name = work[work.size - 1]
    work = work.take(work.size - 1)
    next if charge.reached.include?(next_name)

    found = current.reaches[next_name]
    charge = charge.with(nodes: charge.nodes + found.size, reached: charge.reached.add(next_name))
    return over(cx, current, root) if charge.nodes > BUDGET or charge.reached.size > INSTANCES

    current = current.with(reaches: current.reaches.put(next_name, found.with(roots: found.roots.push(root))))
    work = work.concat(found.asks)
  end

  ok(current.with(charges: current.charges.put(root, charge)))
end

## Whether `problem` is a function past its budget, which is reported at the function itself, whichever copy or
## instance went past it: no note of a copy or an instance is added to it.
def at_root?(problem: Failure.Problem) -> Bool
  problem.code == "CHECK-EXPANSION-LIMIT" and problem.message.end_with?(over_tail())
end

## A problem in a copy of the body of `node`, with a note at the head that names the field of that copy.
def in_copy(problem: String, head: Source.Span, owner: String, field: String) -> String
  found = Failure.unpack(problem)
  return problem if at_root?(found)

  label = Failure.Label(span: head, text: "in the copy for field \"#{field}\" of #{T.display_name(owner)}")

  Failure.pack(found.with(labels: found.labels.push(label)))
end

## True for `T.build do |field| ... end` as the linker writes it: a method call `build` on a type name with one block.
def build?(node: Ast.MethodCall) -> Bool
  return false if node.name != "build" or node.args.size != 1 or node.safe.some?

  build_name(node) != "" and build_block(node).some?
end

## The block of a `T.build`.
def build_block(node: Ast.MethodCall) -> Optional[Ast.BlockLit]
  case node.args[0]
    Ast.Expr.BlockLit(block) if !block.lambda -> some(block)
    _ -> none
  end
end

## The type name a `T.build` is called on, "" for any other receiver.
def build_name(node: Ast.MethodCall) -> String
  case node.target
    Ast.Expr.TypeName(name) -> name.name
    _ -> ""
  end
end

## The struct type a `T.build` makes: the type bound to a type parameter in an instance, else a declared struct with no
## type parameters. Anything else, or a struct with no fields, is CHECK-COMPTIME-STRUCT at the type name.
def build_owner(cx: State.Cx, st: State.St, node: Ast.MethodCall) -> Result[T.Type]
  name = build_name(node)
  found = cx.bound_types.get(name)
  if found.none? and cx.structs.has_key?(name) and !cx.aliases.has_key?(name)
    if cx.struct_params.get(name, []).empty?
      found = some(T.Type.Struct(name, []))
    end
  end

  if found.some? and T.tag(found.unwrap!) == "Struct" and cx.structs.has_key?(T.name(found.unwrap!))
    return ok(found.unwrap!) if !cx.structs[T.name(found.unwrap!)].empty?
  end

  message = "T.build makes a struct with fields, and #{T.display_name(name)} is not one"
  help = "call build on a struct with fields, such as User.build do |field| ... end"
  if cx.aliases.has_key?(name)
    message = "T.build is called on the struct itself, and #{T.display_name(name)} is a type alias"
    help = "call build on the struct that the alias names"
  elsif !cx.struct_params.get(name, []).empty?
    message = "T.build makes a struct with no type parameters, and #{T.display_name(name)} has some"
    help = "build it in a template, T.build with T bound to the struct with its type arguments"
  end

  error(State.fail_help(cx, st, "CHECK-COMPTIME-STRUCT", message, Ast.expr_span(node.target), help))
end

## The statements of a copy of a `T.build` block with each `comptime if` at its end replaced by the branch the field
## takes, so that the last statement is the field's value. A `comptime if` with no branch for the field, or whose
## branch is empty, stays at the end, where it gives no value.
def tail_value(cx: State.Cx, st: State.St, statements: List[Ast.Stmt]) -> Result[List[Ast.Stmt]]
  body = statements
  while !body.empty?
    last = body[body.size - 1]
    case last
      Ast.Stmt.If(node) if node.compile_time ->
        chosen = try choose(cx, st, node)
        return ok(body) if chosen < 0

        branch: List[Ast.Stmt] = []
        if chosen < node.branches.size
          branch = node.branches[chosen].body
        else
          branch = node.else_body.unwrap!
        end

        return ok(body) if branch.empty?

        body = body.take(body.size - 1).concat(branch)
      _ -> return ok(body)
    end
  end

  ok(body)
end

## The index of the branch of a `comptime if` whose condition holds for the fields bound in `cx`: the first one, the
## number of branches for the else, or -1 when none holds and there is no else. Every condition is a compile-time fact
## (`facts`), or the `if` is CHECK-COMPTIME-CONDITION at that condition.
def choose(cx: State.Cx, st: State.St, node: Ast.IfStmt) -> Result[Int]
  chosen = -1
  at = 0
  for branch in node.branches
    holds = try fact(cx, st, branch.condition, branch.condition)
    if holds and chosen < 0
      chosen = at
    end

    at += 1
  end

  return ok(chosen) if chosen >= 0 or node.else_body.none?

  ok(node.branches.size)
end

## The modules with each `comptime for` that was checked replaced by the statements of its copies (State.St.unrolled),
## so the lowering sees only plain code. A loop that is not in `unrolled` stays, and the lowering refuses it.
def expand(modules: List[Linker.LinkedModule], unrolled: Map[Int, List[Ast.Stmt]]) -> List[Linker.LinkedModule]
  return modules if unrolled.empty?

  modules.map do |module: Linker.LinkedModule|
    module.with(declarations: module.declarations.map do |decl: Ast.Decl| expand_decl(decl, unrolled) end)
  end
end

## The copies of each `T.build` (State.St.built) with the `comptime for` and `comptime if` inside them expanded.
def expand_built(built: Map[Int, State.Built], unrolled: Map[Int, List[Ast.Stmt]]) -> Map[Int, State.Built]
  out: Map[Int, State.Built] = {}
  for id in built.keys
    fields = built[id].fields.map do |field: State.BuiltField| field.with(body: expand_stmts(field.body, unrolled)) end
    out = out.put(id, built[id].with(fields: fields))
  end

  out
end

private

# `field.type == Type`, `field.type != Type`, `field.name == "text"`, `field.name != "text"`, a type test
# (`field.type.struct?`, `optional?`, `list?`), and `!`, `and` and `or` of those. Both sides of `and` and `or` are
# checked, so a wrong condition is found whatever the field.
def fact(cx: State.Cx, st: State.St, condition: Ast.Expr, whole: Ast.Expr) -> Result[Bool]
  case condition
    Ast.Expr.Unary(node) ->
      if node.op == "not"
        holds = try fact(cx, st, node.operand, whole)
        return ok(!holds)
      end

    Ast.Expr.Binary(node) ->
      if node.op == "and" or node.op == "or"
        left = try fact(cx, st, node.left, whole)
        right = try fact(cx, st, node.right, whole)
        return ok(left and right) if node.op == "and"

        return ok(left or right)
      end

      if node.op == "equal" or node.op == "not-equal"
        same = try equal(cx, st, node, whole)
        return ok(same == (node.op == "equal"))
      end

    Ast.Expr.FieldAccess(node) ->
      if TYPE_TESTS.include?(node.name) and node.safe.none?
        type = try field_type(cx, st, node.target, whole, false)
        return ok(T.tag(type) == "Struct") if node.name == "struct?"

        return ok(T.tag(type) == "Optional") if node.name == "optional?"

        return ok(T.tag(type) == "List")
      end

    _ -> return error(not_a_fact(cx, st, whole))
  end

  error(not_a_fact(cx, st, whole))
end

def equal(cx: State.Cx, st: State.St, node: Ast.Binary, whole: Ast.Expr) -> Result[Bool]
  case node.right
    Ast.Expr.TypeName(name) ->
      type = try field_type(cx, st, node.left, whole, true)
      ref = Ast.TypeRef(id: name.id, name: name.name, args: name.args, span: name.span)
      other = try CheckTypes.resolve_type(cx, st, ref, false)
      return ok(T.same?(type, other)) if !CheckTypes.has_variables?(other)

      message = "#{T.to_text(other)} holds a type parameter of the function"
      help = "a type parameter is not known when the comptime if is checked"
      error(State.fail_help(cx, st, "CHECK-COMPTIME-CONDITION", message, Ast.expr_span(whole), help))
    Ast.Expr.Literal(literal) ->
      field = try field_of(cx, st, node.left, "name", whole)
      case literal.value
        Ast.LitValue.Text(text) -> name_is(cx, st, field, text, whole)
        _ -> error(not_a_fact(cx, st, whole))
      end

    _ -> error(not_a_fact(cx, st, whole))
  end
end

# Whether the field is the one named `text`; a name that no field of the struct has would drop the branch for every
# field, so it is refused.
def name_is(cx: State.Cx, st: State.St, field: State.ComptimeField, text: String, whole: Ast.Expr) -> Result[Bool]
  return ok(field.name == text) if cx.structs[field.owner].any? do |member| member.name == text end

  message = "#{T.display_name(field.owner)} has no field \"#{text}\""
  help = "compare field.name with the name of a field of #{T.display_name(field.owner)}"
  error(State.fail_help(cx, st, "CHECK-COMPTIME-CONDITION", message, Ast.expr_span(whole), help))
end

# The type of the field that `field.type` names. A field whose type holds a type parameter of a generic struct has no
# type known before a value binds it; a type test (`exact` false) still reads the outer type, `List[T]` being a list.
def field_type(cx: State.Cx, st: State.St, expr: Ast.Expr, whole: Ast.Expr, exact: Bool) -> Result[T.Type]
  field = try field_of(cx, st, expr, "type", whole)
  type = field.type
  return ok(type) if !CheckTypes.has_variables?(type) or (!exact and T.tag(type) != "Var")

  message = "the type of field \"#{field.name}\" of #{T.display_name(field.owner)} is #{T.to_text(type)}, "
  message += "which holds a type parameter of the struct"
  help = "test field.name, or loop over a struct whose field types are known"
  error(State.fail_help(cx, st, "CHECK-COMPTIME-CONDITION", message, Ast.expr_span(whole), help))
end

# The field of a `comptime for` that `field.member` reads.
def field_of(
  cx: State.Cx,
  st: State.St,
  expr: Ast.Expr,
  member: String,
  whole: Ast.Expr,
) -> Result[State.ComptimeField]
  case expr
    Ast.Expr.FieldAccess(node) ->
      if node.name == member and node.safe.none?
        case node.target
          Ast.Expr.Name(name) -> return ok(cx.comptime_fields[name.name]) if cx.comptime_fields.has_key?(name.name)
          _ -> return error(not_a_fact(cx, st, whole))
        end
      end

    _ -> return error(not_a_fact(cx, st, whole))
  end

  error(not_a_fact(cx, st, whole))
end

def not_a_fact(cx: State.Cx, st: State.St, whole: Ast.Expr) -> String
  State.fail_help(
    cx,
    st,
    "CHECK-COMPTIME-CONDITION",
    "a comptime if tests the field of a comptime for around it",
    Ast.expr_span(whole),
    "test field.type == Int, field.name == \"id\" or field.type.struct?, joined with !, and, or",
  )
end

def members_of(cx: State.Cx, head: Ast.Expr) -> Optional[T.Type]
  case head
    Ast.Expr.FieldAccess(access) ->
      case access.target
        Ast.Expr.TypeName(name) ->
          return none if access.name != "members" or access.safe.some? or !name.args.empty?

          bound = cx.bound_types.get(name.name)
          if bound.some?
            return none if T.tag(bound.unwrap!) != "Struct" or !cx.structs.has_key?(T.name(bound.unwrap!))

            return bound
          end

          return none if !cx.structs.has_key?(name.name) or cx.aliases.has_key?(name.name)

          some(T.Type.Struct(name.name, []))
        _ -> none
      end

    _ -> none
  end
end

def expand_decl(decl: Ast.Decl, unrolled: Map[Int, List[Ast.Stmt]]) -> Ast.Decl
  case decl
    Ast.Decl.Function(node) -> Ast.Decl.Function(node.with(body: expand_stmts(node.body, unrolled)))
    Ast.Decl.Export(node) -> Ast.Decl.Export(node.with(declaration: expand_decl(node.declaration, unrolled)))
    _ -> decl
  end
end

def expand_stmts(statements: List[Ast.Stmt], unrolled: Map[Int, List[Ast.Stmt]]) -> List[Ast.Stmt]
  out: List[Ast.Stmt] = []
  for statement in statements
    case statement
      Ast.Stmt.For(node) ->
        copies = unrolled.get(node.id)
        if node.compile_time and copies.some?
          out = out.concat(expand_stmts(copies.unwrap!, unrolled))
        else
          out = out.push(Ast.Stmt.For(node.with(body: expand_stmts(node.body, unrolled))))
        end

      Ast.Stmt.If(node) ->
        chosen = unrolled.get(node.id)
        if node.compile_time and chosen.some?
          out = out.concat(expand_stmts(chosen.unwrap!, unrolled))
        else
          out = out.push(expand_stmt(statement, unrolled))
        end

      _ -> out = out.push(expand_stmt(statement, unrolled))
    end
  end

  out
end

def expand_stmt(statement: Ast.Stmt, unrolled: Map[Int, List[Ast.Stmt]]) -> Ast.Stmt
  case statement
    Ast.Stmt.If(node) ->
      branches = node.branches.map do |branch: Ast.IfBranch| branch.with(body: expand_stmts(branch.body, unrolled)) end
      else_body = node.else_body.map do |body: List[Ast.Stmt]| expand_stmts(body, unrolled) end
      Ast.Stmt.If(node.with(branches: branches, else_body: else_body))
    Ast.Stmt.While(node) -> Ast.Stmt.While(node.with(body: expand_stmts(node.body, unrolled)))
    Ast.Stmt.Case(node) -> Ast.Stmt.Case(expand_case(node, unrolled))
    Ast.Stmt.Binding(node) -> Ast.Stmt.Binding(node.with(value: expand_value(node.value, unrolled)))
    Ast.Stmt.Expression(node) -> Ast.Stmt.Expression(node.with(value: expand_value(node.value, unrolled)))
    Ast.Stmt.Return(node) ->
      Ast.Stmt.Return(node.with(value: node.value.map do |value: Ast.Expr| expand_value(value, unrolled) end))
    _ -> statement
  end
end

# A case that gives a value holds statements, and the parser puts one as a whole value or as the right side of a
# compound assignment; every expression position is walked so any other place is expanded too. A block or a lambda
# never holds a copy (check_stmt.agc refuses a comptime loop there).
def expand_value(value: Ast.Expr, unrolled: Map[Int, List[Ast.Stmt]]) -> Ast.Expr
  case value
    Ast.Expr.Case(node) -> Ast.Expr.Case(expand_case(node, unrolled))
    Ast.Expr.Call(node) ->
      Ast.Expr.Call(node.with(args: values(node.args, unrolled), named: named(node.named, unrolled)))
    Ast.Expr.EnumConstructor(node) ->
      Ast.Expr.EnumConstructor(node.with(args: values(node.args, unrolled), named: named(node.named, unrolled)))
    Ast.Expr.Invoke(node) ->
      Ast.Expr.Invoke(node.with(target: expand_value(node.target, unrolled), args: values(node.args, unrolled)))
    Ast.Expr.Construct(node) -> Ast.Expr.Construct(node.with(args: named(node.args, unrolled)))
    Ast.Expr.Update(node) ->
      Ast.Expr.Update(node.with(target: expand_value(node.target, unrolled), args: named(node.args, unrolled)))
    Ast.Expr.ListLit(node) -> Ast.Expr.ListLit(node.with(elements: values(node.elements, unrolled)))
    Ast.Expr.MapLit(node) ->
      entries = node.entries.map do |entry: Ast.MapEntry|
        entry.with(key: expand_value(entry.key, unrolled), value: expand_value(entry.value, unrolled))
      end

      Ast.Expr.MapLit(node.with(entries: entries))
    Ast.Expr.FieldAccess(node) -> Ast.Expr.FieldAccess(node.with(target: expand_value(node.target, unrolled)))
    Ast.Expr.MethodCall(node) ->
      target = expand_value(node.target, unrolled)
      Ast.Expr.MethodCall(
        node.with(target: target, args: values(node.args, unrolled), named: named(node.named, unrolled)),
      )
    Ast.Expr.Interpolation(node) ->
      parts = node.parts.map do |part: Ast.Part|
        case part
          Ast.Part.Code(code) -> Ast.Part.Code(expand_value(code, unrolled))
          Ast.Part.Text(_) -> part
        end
      end

      Ast.Expr.Interpolation(node.with(parts: parts))
    Ast.Expr.Index(node) ->
      Ast.Expr.Index(node.with(target: expand_value(node.target, unrolled), index: expand_value(node.index, unrolled)))
    Ast.Expr.Try(node) -> Ast.Expr.Try(node.with(operand: expand_value(node.operand, unrolled)))
    Ast.Expr.Unary(node) -> Ast.Expr.Unary(node.with(operand: expand_value(node.operand, unrolled)))
    Ast.Expr.Binary(node) ->
      Ast.Expr.Binary(node.with(left: expand_value(node.left, unrolled), right: expand_value(node.right, unrolled)))
    Ast.Expr.Typed(node) -> Ast.Expr.Typed(node.with(target: expand_value(node.target, unrolled)))
    _ -> value
  end
end

def values(nodes: List[Ast.Expr], unrolled: Map[Int, List[Ast.Stmt]]) -> List[Ast.Expr]
  nodes.map do |node: Ast.Expr| expand_value(node, unrolled) end
end

def named(nodes: List[Ast.NamedArg], unrolled: Map[Int, List[Ast.Stmt]]) -> List[Ast.NamedArg]
  nodes.map do |node: Ast.NamedArg| node.with(value: expand_value(node.value, unrolled)) end
end

def expand_case(node: Ast.CaseStmt, unrolled: Map[Int, List[Ast.Stmt]]) -> Ast.CaseStmt
  node.with(arms: node.arms.map do |arm: Ast.CaseArm| arm.with(body: expand_stmts(arm.body, unrolled)) end)
end

# The function reaching the instance `holder` that has spent the most.
def most_spent(st: State.St, holder: String) -> String
  found = ""
  for root in st.reaches[holder].roots
    if found == "" or st.charges[root].nodes > st.charges[found].nodes
      found = root
    end
  end

  found
end

def over_tail() -> String = " nodes or #{INSTANCES} template instances"

# CHECK-EXPANSION-LIMIT at the name of the function `root`, so that where it is reported depends only on that function.
def over(cx: State.Cx, st: State.St, root: String) -> Result[State.St]
  charge = st.charges[root]
  message = "#{T.display_name(root)} expands to more than #{BUDGET}#{over_tail()}"
  help = "its comptime copies count, and so does every template instance it reaches, with the instances those ask "
  help += "for; nest fewer loops, call templates with fewer types, or split the function"
  problem = Failure.problem(
    charge.file,
    charge.signature,
    "CHECK-EXPANSION-LIMIT",
    message,
    charge.span,
    Diag.Help.Hint(help),
  )

  error(Failure.pack(problem))
end
