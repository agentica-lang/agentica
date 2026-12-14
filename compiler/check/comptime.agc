## `comptime for field in Type.members` (docs/grammar/06-semantics.md): the head it accepts, the note a problem in a
## copy of its body gets, and the expansion that puts the checked copies in place of each loop for the lowering.
## check_stmt.agc copies and checks the body once per field (AstCopy.copy_body, with ids after the program's).

import Failure from "../diagnostics/problem"
import Linker from "../modules/linker"
import Ast from "../syntax/ast"
import T from "../syntax/types"
import State from "check_state"

## The linked name of the struct whose fields the loop iterates: the head is `S.members` with S a struct or a builtin
## record. Anything else is CHECK-COMPTIME-ITERABLE at the head.
def owner(cx: State.Cx, st: State.St, node: Ast.ForStmt) -> Result[String]
  found = members_of(cx, node.iterable)
  return ok(found.unwrap!) if found.some? and !cx.structs[found.unwrap!].empty?

  if found.some?
    return error(
      State.fail_help(
        cx,
        st,
        "CHECK-COMPTIME-ITERABLE",
        "#{T.display_name(found.unwrap!)} has no fields, so the body would never be checked",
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

## A problem in a copy of the body of `node`, with a note at the head that names the field of that copy.
def in_copy(problem: String, node: Ast.ForStmt, owner: String, field: String) -> String
  found = Failure.unpack(problem)
  label = Failure.Label(
    span: Ast.expr_span(node.iterable),
    text: "in the copy for field \"#{field}\" of #{T.display_name(owner)}",
  )

  Failure.pack(found.with(labels: found.labels.push(label)))
end

## The modules with each `comptime for` that was checked replaced by the statements of its copies (State.St.unrolled),
## so the lowering sees only plain code. A loop that is not in `unrolled` stays, and the lowering refuses it.
def expand(modules: List[Linker.LinkedModule], unrolled: Map[Int, List[Ast.Stmt]]) -> List[Linker.LinkedModule]
  return modules if unrolled.empty?

  modules.map do |module: Linker.LinkedModule|
    module.with(declarations: module.declarations.map do |decl: Ast.Decl| expand_decl(decl, unrolled) end)
  end
end

private

def members_of(cx: State.Cx, head: Ast.Expr) -> Optional[String]
  case head
    Ast.Expr.FieldAccess(access) ->
      case access.target
        Ast.Expr.TypeName(name) ->
          return none if access.name != "members" or access.safe.some? or !name.args.empty?
          return none if !cx.structs.has_key?(name.name) or cx.aliases.has_key?(name.name)

          some(name.name)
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
