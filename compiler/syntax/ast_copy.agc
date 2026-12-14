## A copy of a tree with fresh node ids and the same spans. The copy numbers its nodes from a first id without gaps,
## keeping the relative order of the original ids; nodes that share an id (a TypedTarget and its target) share it in
## the copy too. A copy of a linked tree does not keep the linker's layout of receiver ids (total + the id of a call,
## Linker.Linked.ids): a table sized by ids must grow to next_id.

import Ast from "ast"

## A copied function, the first id after the ids of the copy, and the id in the copy of each id of the original.
struct FunctionCopy
  node: Ast.FunctionDecl
  next_id: Int
  ids: Map[Int, Int]
end

## A copied list of statements, the first id after the ids of the copy, and the id in the copy of each id of the
## original.
struct BodyCopy
  body: List[Ast.Stmt]
  next_id: Int
  ids: Map[Int, Int]
end

## A copy of a function whose ids start at first_id.
def copy_function(node: Ast.FunctionDecl, first_id: Int) -> FunctionCopy
  ids = numbering(ids_function([], node), first_id)
  FunctionCopy(node: fresh_function(node, ids), next_id: first_id + ids.size, ids: ids)
end

## A copy of a list of statements whose ids start at first_id.
def copy_body(body: List[Ast.Stmt], first_id: Int) -> BodyCopy
  ids = numbering(ids_stmts([], body), first_id)
  BodyCopy(body: fresh_stmts(body, ids), next_id: first_id + ids.size, ids: ids)
end

## A copy of a program whose ids start at first_id.
def copy_program(program: Ast.Program, first_id: Int) -> Ast.Program
  found: List[Int] = [program.id]
  for decl in program.declarations
    found = ids_decl(found, decl)
  end

  ids = numbering(found, first_id)
  program.with(id: at(ids, program.id), declarations: fresh_decls(program.declarations, ids))
end

private

def numbering(found: List[Int], first_id: Int) -> Map[Int, Int]
  ids: Map[Int, Int] = {}
  next_id = first_id
  for id in found.uniq.sort
    ids = ids.put(id, next_id)
    next_id += 1
  end

  ids
end

def at(ids: Map[Int, Int], id: Int) -> Int = ids.get(id, -1)

def ids_type(found: List[Int], node: Ast.TypeRef) -> List[Int]
  out = found
  for arg in node.args
    out = ids_type(out, arg)
  end

  out.push(node.id)
end

def ids_types(found: List[Int], nodes: List[Ast.TypeRef]) -> List[Int]
  out = found
  for node in nodes
    out = ids_type(out, node)
  end

  out
end

def ids_optional_type(found: List[Int], node: Optional[Ast.TypeRef]) -> List[Int]
  case node
    some(type) -> ids_type(found, type)
    none -> found
  end
end

def ids_optional_expr(found: List[Int], node: Optional[Ast.Expr]) -> List[Int]
  case node
    some(expr) -> ids_expr(found, expr)
    none -> found
  end
end

def ids_exprs(found: List[Int], nodes: List[Ast.Expr]) -> List[Int]
  out = found
  for node in nodes
    out = ids_expr(out, node)
  end

  out
end

def ids_named(found: List[Int], nodes: List[Ast.NamedArg]) -> List[Int]
  out = found
  for node in nodes
    out = ids_expr(out, node.value).push(node.id)
  end

  out
end

def ids_params(found: List[Int], nodes: List[Ast.Param]) -> List[Int]
  out = found
  for node in nodes
    out = ids_optional_expr(ids_type(out, node.type), node.default).push(node.id)
  end

  out
end

def ids_function(found: List[Int], node: Ast.FunctionDecl) -> List[Int]
  ids_stmts(ids_type(ids_params(found, node.params), node.result), node.body).push(node.id)
end

def ids_decl(found: List[Int], decl: Ast.Decl) -> List[Int]
  case decl
    Ast.Decl.Import(node) -> found.push(node.id)
    Ast.Decl.Reexport(node) -> found.push(node.id)
    Ast.Decl.Export(node) -> ids_decl(found, node.declaration).push(node.id)
    Ast.Decl.Function(node) -> ids_function(found, node)
    Ast.Decl.Struct(node) ->
      out = found
      for field in node.fields
        out = ids_optional_expr(ids_type(out, field.type), field.default).push(field.id)
      end

      out.push(node.id)
    Ast.Decl.Enum(node) ->
      out = found
      for variant in node.variants
        out = ids_types(out, variant.payload_types).push(variant.id)
      end

      out.push(node.id)
    Ast.Decl.TypeAlias(node) -> ids_type(found, node.target).push(node.id)
    Ast.Decl.Resource(node) ->
      case node.callback
        some(callback) -> ids_type(ids_params(found, callback.params), callback.result).push(node.id)
        none -> found.push(node.id)
      end

    Ast.Decl.Constant(node) -> ids_expr(ids_optional_type(found, node.type), node.value).push(node.id)
    Ast.Decl.Module(node) ->
      out = found
      for inner in node.declarations
        out = ids_decl(out, inner)
      end

      out.push(node.id)
  end
end

def ids_stmts(found: List[Int], nodes: List[Ast.Stmt]) -> List[Int]
  out = found
  for node in nodes
    out = ids_stmt(out, node)
  end

  out
end

def ids_stmt(found: List[Int], stmt: Ast.Stmt) -> List[Int]
  case stmt
    Ast.Stmt.Binding(node) -> ids_expr(ids_optional_type(found, node.type), node.value).push(node.id)
    Ast.Stmt.Return(node) -> ids_optional_expr(found, node.value).push(node.id)
    Ast.Stmt.Expression(node) -> ids_expr(found, node.value).push(node.id)
    Ast.Stmt.If(node) ->
      out = found
      for branch in node.branches
        out = ids_stmts(ids_expr(out, branch.condition), branch.body).push(branch.id)
      end

      case node.else_body
        some(body) -> ids_stmts(out, body).push(node.id)
        none -> out.push(node.id)
      end

    Ast.Stmt.While(node) -> ids_stmts(ids_expr(found, node.condition), node.body).push(node.id)
    Ast.Stmt.For(node) -> ids_stmts(ids_expr(found, node.iterable), node.body).push(node.id)
    Ast.Stmt.Control(node) -> found.push(node.id)
    Ast.Stmt.Case(node) -> ids_case(found, node)
  end
end

def ids_case(found: List[Int], node: Ast.CaseStmt) -> List[Int]
  out = ids_expr(found, node.value)
  for arm in node.arms
    out = ids_stmts(ids_optional_expr(ids_pattern(out, arm.pattern), arm.guard), arm.body).push(arm.id)
  end

  out.push(node.id)
end

def ids_pattern(found: List[Int], pattern: Ast.Pattern) -> List[Int]
  case pattern
    Ast.Pattern.Wildcard(node) -> found.push(node.id)
    Ast.Pattern.Literal(node) -> found.push(node.id)
    Ast.Pattern.Variant(node) ->
      out = found
      for slot in node.slots
        case slot
          Ast.Slot.Nested(inner) -> out = ids_pattern(out, inner)
          _ -> out = out
        end
      end

      out.push(node.id)
    Ast.Pattern.Or(node) ->
      out = found
      for inner in node.patterns
        out = ids_pattern(out, inner)
      end

      out.push(node.id)
  end
end

def ids_expr(found: List[Int], expr: Ast.Expr) -> List[Int]
  case expr
    Ast.Expr.Literal(node) -> found.push(node.id)
    Ast.Expr.Name(node) -> found.push(node.id)
    Ast.Expr.Call(node) -> ids_named(ids_exprs(found, node.args), node.named).push(node.id)
    Ast.Expr.EnumConstructor(node) -> ids_named(ids_exprs(found, node.args), node.named).push(node.id)
    Ast.Expr.FunctionRef(node) -> found.push(node.id)
    Ast.Expr.Invoke(node) -> ids_exprs(ids_expr(found, node.target), node.args).push(node.id)
    Ast.Expr.Construct(node) -> ids_named(found, node.args).push(node.id)
    Ast.Expr.Update(node) -> ids_named(ids_expr(found, node.target), node.args).push(node.id)
    Ast.Expr.ListLit(node) -> ids_exprs(found, node.elements).push(node.id)
    Ast.Expr.MapLit(node) ->
      out = found
      for entry in node.entries
        out = ids_expr(ids_expr(out, entry.key), entry.value).push(entry.id)
      end

      out.push(node.id)
    Ast.Expr.FieldAccess(node) -> ids_expr(found, node.target).push(node.id)
    Ast.Expr.MethodCall(node) ->
      ids_named(ids_exprs(ids_expr(found, node.target), node.args), node.named).push(node.id)
    Ast.Expr.Interpolation(node) ->
      out = found
      for part in node.parts
        case part
          Ast.Part.Code(code) -> out = ids_expr(out, code)
          Ast.Part.Text(_) -> out = out
        end
      end

      out.push(node.id)
    Ast.Expr.BlockLit(node) ->
      out = found
      for param in node.params
        out = ids_optional_type(out, param.type).push(param.id)
      end

      ids_stmts(out, node.body).push(node.id)
    Ast.Expr.Index(node) -> ids_expr(ids_expr(found, node.target), node.index).push(node.id)
    Ast.Expr.Try(node) -> ids_expr(found, node.operand).push(node.id)
    Ast.Expr.Unary(node) -> ids_expr(found, node.operand).push(node.id)
    Ast.Expr.Binary(node) -> ids_expr(ids_expr(found, node.left), node.right).push(node.id)
    Ast.Expr.TypeName(node) -> ids_types(found, node.args).push(node.id)
    Ast.Expr.Typed(node) -> ids_expr(found, node.target).push(node.id)
    Ast.Expr.ConstRef(node) -> found.push(node.id)
    Ast.Expr.RegexLit(node) -> ids_expr(found, node.call).push(node.id)
    Ast.Expr.EagLit(node) -> ids_expr(found, node.call).push(node.id)
    Ast.Expr.Case(node) -> ids_case(found, node)
  end
end

def fresh_type(node: Ast.TypeRef, ids: Map[Int, Int]) -> Ast.TypeRef
  node.with(id: at(ids, node.id), args: fresh_types(node.args, ids))
end

def fresh_types(nodes: List[Ast.TypeRef], ids: Map[Int, Int]) -> List[Ast.TypeRef]
  nodes.map do |node: Ast.TypeRef| fresh_type(node, ids) end
end

def fresh_optional_type(node: Optional[Ast.TypeRef], ids: Map[Int, Int]) -> Optional[Ast.TypeRef]
  case node
    some(type) -> some(fresh_type(type, ids))
    none -> none
  end
end

def fresh_optional_expr(node: Optional[Ast.Expr], ids: Map[Int, Int]) -> Optional[Ast.Expr]
  case node
    some(expr) -> some(fresh_expr(expr, ids))
    none -> none
  end
end

def fresh_exprs(nodes: List[Ast.Expr], ids: Map[Int, Int]) -> List[Ast.Expr]
  nodes.map do |node: Ast.Expr| fresh_expr(node, ids) end
end

def fresh_named(nodes: List[Ast.NamedArg], ids: Map[Int, Int]) -> List[Ast.NamedArg]
  nodes.map do |node: Ast.NamedArg| node.with(id: at(ids, node.id), value: fresh_expr(node.value, ids)) end
end

def fresh_params(nodes: List[Ast.Param], ids: Map[Int, Int]) -> List[Ast.Param]
  nodes.map do |node: Ast.Param|
    node.with(id: at(ids, node.id), type: fresh_type(node.type, ids), default: fresh_optional_expr(node.default, ids))
  end
end

def fresh_function(node: Ast.FunctionDecl, ids: Map[Int, Int]) -> Ast.FunctionDecl
  node.with(
    id: at(ids, node.id),
    params: fresh_params(node.params, ids),
    result: fresh_type(node.result, ids),
    body: fresh_stmts(node.body, ids),
  )
end

def fresh_decls(nodes: List[Ast.Decl], ids: Map[Int, Int]) -> List[Ast.Decl]
  nodes.map do |node: Ast.Decl| fresh_decl(node, ids) end
end

def fresh_decl(decl: Ast.Decl, ids: Map[Int, Int]) -> Ast.Decl
  case decl
    Ast.Decl.Import(node) -> Ast.Decl.Import(node.with(id: at(ids, node.id)))
    Ast.Decl.Reexport(node) -> Ast.Decl.Reexport(node.with(id: at(ids, node.id)))
    Ast.Decl.Export(node) ->
      Ast.Decl.Export(node.with(id: at(ids, node.id), declaration: fresh_decl(node.declaration, ids)))
    Ast.Decl.Function(node) -> Ast.Decl.Function(fresh_function(node, ids))
    Ast.Decl.Struct(node) ->
      fields = node.fields.map do |field: Ast.FieldDecl|
        field.with(
          id: at(ids, field.id),
          type: fresh_type(field.type, ids),
          default: fresh_optional_expr(field.default, ids),
        )
      end

      Ast.Decl.Struct(node.with(id: at(ids, node.id), fields: fields))
    Ast.Decl.Enum(node) ->
      variants = node.variants.map do |variant: Ast.EnumVariant|
        variant.with(id: at(ids, variant.id), payload_types: fresh_types(variant.payload_types, ids))
      end

      Ast.Decl.Enum(node.with(id: at(ids, node.id), variants: variants))
    Ast.Decl.TypeAlias(node) ->
      Ast.Decl.TypeAlias(node.with(id: at(ids, node.id), target: fresh_type(node.target, ids)))
    Ast.Decl.Resource(node) ->
      callback = node.callback.map do |found: Ast.Callback|
        found.with(params: fresh_params(found.params, ids), result: fresh_type(found.result, ids))
      end

      Ast.Decl.Resource(node.with(id: at(ids, node.id), callback: callback))
    Ast.Decl.Constant(node) ->
      Ast.Decl.Constant(
        node.with(id: at(ids, node.id), type: fresh_optional_type(node.type, ids), value: fresh_expr(node.value, ids)),
      )
    Ast.Decl.Module(node) ->
      Ast.Decl.Module(node.with(id: at(ids, node.id), declarations: fresh_decls(node.declarations, ids)))
  end
end

def fresh_stmts(nodes: List[Ast.Stmt], ids: Map[Int, Int]) -> List[Ast.Stmt]
  nodes.map do |node: Ast.Stmt| fresh_stmt(node, ids) end
end

def fresh_stmt(stmt: Ast.Stmt, ids: Map[Int, Int]) -> Ast.Stmt
  case stmt
    Ast.Stmt.Binding(node) ->
      Ast.Stmt.Binding(
        node.with(id: at(ids, node.id), type: fresh_optional_type(node.type, ids), value: fresh_expr(node.value, ids)),
      )
    Ast.Stmt.Return(node) ->
      Ast.Stmt.Return(node.with(id: at(ids, node.id), value: fresh_optional_expr(node.value, ids)))
    Ast.Stmt.Expression(node) ->
      Ast.Stmt.Expression(node.with(id: at(ids, node.id), value: fresh_expr(node.value, ids)))
    Ast.Stmt.If(node) ->
      branches = node.branches.map do |branch: Ast.IfBranch|
        branch.with(
          id: at(ids, branch.id),
          condition: fresh_expr(branch.condition, ids),
          body: fresh_stmts(branch.body, ids),
        )
      end

      else_body = node.else_body.map do |body: List[Ast.Stmt]| fresh_stmts(body, ids) end
      Ast.Stmt.If(node.with(id: at(ids, node.id), branches: branches, else_body: else_body))
    Ast.Stmt.While(node) ->
      Ast.Stmt.While(
        node.with(id: at(ids, node.id), condition: fresh_expr(node.condition, ids), body: fresh_stmts(node.body, ids)),
      )
    Ast.Stmt.For(node) ->
      Ast.Stmt.For(
        node.with(id: at(ids, node.id), iterable: fresh_expr(node.iterable, ids), body: fresh_stmts(node.body, ids)),
      )
    Ast.Stmt.Control(node) -> Ast.Stmt.Control(node.with(id: at(ids, node.id)))
    Ast.Stmt.Case(node) -> Ast.Stmt.Case(fresh_case(node, ids))
  end
end

def fresh_case(node: Ast.CaseStmt, ids: Map[Int, Int]) -> Ast.CaseStmt
  arms = node.arms.map do |arm: Ast.CaseArm|
    arm.with(
      id: at(ids, arm.id),
      pattern: fresh_pattern(arm.pattern, ids),
      guard: fresh_optional_expr(arm.guard, ids),
      body: fresh_stmts(arm.body, ids),
    )
  end

  node.with(id: at(ids, node.id), value: fresh_expr(node.value, ids), arms: arms)
end

def fresh_pattern(pattern: Ast.Pattern, ids: Map[Int, Int]) -> Ast.Pattern
  case pattern
    Ast.Pattern.Wildcard(node) -> Ast.Pattern.Wildcard(node.with(id: at(ids, node.id)))
    Ast.Pattern.Literal(node) -> Ast.Pattern.Literal(node.with(id: at(ids, node.id)))
    Ast.Pattern.Variant(node) ->
      slots = node.slots.map do |slot: Ast.Slot|
        case slot
          Ast.Slot.Nested(inner) -> Ast.Slot.Nested(fresh_pattern(inner, ids))
          _ -> slot
        end
      end

      Ast.Pattern.Variant(node.with(id: at(ids, node.id), slots: slots))
    Ast.Pattern.Or(node) ->
      patterns = node.patterns.map do |inner: Ast.Pattern| fresh_pattern(inner, ids) end
      Ast.Pattern.Or(node.with(id: at(ids, node.id), patterns: patterns))
  end
end

def fresh_expr(expr: Ast.Expr, ids: Map[Int, Int]) -> Ast.Expr
  case expr
    Ast.Expr.Literal(node) -> Ast.Expr.Literal(node.with(id: at(ids, node.id)))
    Ast.Expr.Name(node) -> Ast.Expr.Name(node.with(id: at(ids, node.id)))
    Ast.Expr.Call(node) ->
      Ast.Expr.Call(
        node.with(id: at(ids, node.id), args: fresh_exprs(node.args, ids), named: fresh_named(node.named, ids)),
      )
    Ast.Expr.EnumConstructor(node) ->
      Ast.Expr.EnumConstructor(
        node.with(id: at(ids, node.id), args: fresh_exprs(node.args, ids), named: fresh_named(node.named, ids)),
      )
    Ast.Expr.FunctionRef(node) -> Ast.Expr.FunctionRef(node.with(id: at(ids, node.id)))
    Ast.Expr.Invoke(node) ->
      Ast.Expr.Invoke(
        node.with(id: at(ids, node.id), target: fresh_expr(node.target, ids), args: fresh_exprs(node.args, ids)),
      )
    Ast.Expr.Construct(node) -> Ast.Expr.Construct(node.with(id: at(ids, node.id), args: fresh_named(node.args, ids)))
    Ast.Expr.Update(node) ->
      Ast.Expr.Update(
        node.with(id: at(ids, node.id), target: fresh_expr(node.target, ids), args: fresh_named(node.args, ids)),
      )
    Ast.Expr.ListLit(node) ->
      Ast.Expr.ListLit(node.with(id: at(ids, node.id), elements: fresh_exprs(node.elements, ids)))
    Ast.Expr.MapLit(node) ->
      entries = node.entries.map do |entry: Ast.MapEntry|
        entry.with(id: at(ids, entry.id), key: fresh_expr(entry.key, ids), value: fresh_expr(entry.value, ids))
      end

      Ast.Expr.MapLit(node.with(id: at(ids, node.id), entries: entries))
    Ast.Expr.FieldAccess(node) ->
      Ast.Expr.FieldAccess(node.with(id: at(ids, node.id), target: fresh_expr(node.target, ids)))
    Ast.Expr.MethodCall(node) ->
      Ast.Expr.MethodCall(
        node.with(
          id: at(ids, node.id),
          target: fresh_expr(node.target, ids),
          args: fresh_exprs(node.args, ids),
          named: fresh_named(node.named, ids),
        ),
      )
    Ast.Expr.Interpolation(node) ->
      parts = node.parts.map do |part: Ast.Part|
        case part
          Ast.Part.Code(code) -> Ast.Part.Code(fresh_expr(code, ids))
          Ast.Part.Text(_) -> part
        end
      end

      Ast.Expr.Interpolation(node.with(id: at(ids, node.id), parts: parts))
    Ast.Expr.BlockLit(node) ->
      params = node.params.map do |param: Ast.BlockParam|
        param.with(id: at(ids, param.id), type: fresh_optional_type(param.type, ids))
      end

      Ast.Expr.BlockLit(node.with(id: at(ids, node.id), params: params, body: fresh_stmts(node.body, ids)))
    Ast.Expr.Index(node) ->
      Ast.Expr.Index(
        node.with(id: at(ids, node.id), target: fresh_expr(node.target, ids), index: fresh_expr(node.index, ids)),
      )
    Ast.Expr.Try(node) -> Ast.Expr.Try(node.with(id: at(ids, node.id), operand: fresh_expr(node.operand, ids)))
    Ast.Expr.Unary(node) -> Ast.Expr.Unary(node.with(id: at(ids, node.id), operand: fresh_expr(node.operand, ids)))
    Ast.Expr.Binary(node) ->
      Ast.Expr.Binary(
        node.with(id: at(ids, node.id), left: fresh_expr(node.left, ids), right: fresh_expr(node.right, ids)),
      )
    Ast.Expr.TypeName(node) -> Ast.Expr.TypeName(node.with(id: at(ids, node.id), args: fresh_types(node.args, ids)))
    Ast.Expr.Typed(node) -> Ast.Expr.Typed(node.with(id: at(ids, node.id), target: fresh_expr(node.target, ids)))
    Ast.Expr.ConstRef(node) -> Ast.Expr.ConstRef(node.with(id: at(ids, node.id)))
    Ast.Expr.RegexLit(node) -> Ast.Expr.RegexLit(node.with(id: at(ids, node.id), call: fresh_expr(node.call, ids)))
    Ast.Expr.EagLit(node) -> Ast.Expr.EagLit(node.with(id: at(ids, node.id), call: fresh_expr(node.call, ids)))
    Ast.Expr.Case(node) -> Ast.Expr.Case(fresh_case(node, ids))
  end
end
