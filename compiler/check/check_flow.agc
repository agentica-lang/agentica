## What the statements of a body return: whether every path ends in a return, and the help texts that depend only on
## the shape of the code.

import Ast from "../syntax/ast"
import Source from "../syntax/source"
import State from "check_state"

## True when every path of the statements ends in a return. A terminator is always the last statement of its block
## (CHECK-UNREACHABLE-CODE), so only the last one is looked at.
def block_returns?(statements: List[Ast.Stmt]) -> Bool
  return false if statements.size == 0

  returns?(statements[statements.size - 1])
end

## True when the statement never falls through to the next one: a return, break or next, an if with an else whose
## branches all end so, or a case whose arms all do. It does not look into loops or calls (System.exit and the `!`
## functions may halt, but have no "never returns" type), and a try leaves early only on an error.
def ends?(statement: Ast.Stmt) -> Bool
  case statement
    Ast.Stmt.Return(_) -> true
    Ast.Stmt.Control(_) -> true
    Ast.Stmt.If(node) -> if_ends?(node)
    Ast.Stmt.Case(node) -> node.arms.all? do |arm: Ast.CaseArm| block_ends?(arm.body) end
    _ -> false
  end
end

## The help of CHECK-UNREACHABLE-CODE: the statement before the dead one is the terminator, on `line`.
def unreachable_help(terminator: Ast.Stmt, line: Int) -> String
  case terminator
    Ast.Stmt.If(_) -> "every branch of the if above ends with return, break or next; #{fix_text("if")}"
    Ast.Stmt.Case(_) -> "every arm of the case above ends with return, break or next; #{fix_text("case")}"
    Ast.Stmt.Return(_) -> "the block ends at the return on line #{line}; #{fix_text("return")}"
    Ast.Stmt.Control(node) -> "the block ends at the #{node.kind} on line #{line}; #{fix_text(node.kind)}"
    _ -> ""
  end
end

## True when the statements give an error(...) call or none as the value of a return (also inside an if, a loop or a
## case arm) or as the last expression. The call has no type of its own, so a block with such a value may need its
## result type from another path (Stmt.check_block_in). required: the block must give a value, so the branches of a
## last `if` give one.
def gives_error?(statements: List[Ast.Stmt], required: Bool) -> Bool
  return false if statements.size == 0

  last = statements[statements.size - 1]
  case last
    Ast.Stmt.Expression(node) -> error_call?(node.value) or error_returns?(statements)
    Ast.Stmt.Case(node) if Ast.arms_end_with_values?(node) -> error_returns?(statements)
    _ if required -> error_returns?(Ast.tail_returns(statements, true))
    _ -> error_returns?(statements)
  end
end

## The help of CHECK-MISSING-RETURN: what is missing at the end of the body, or "".
def missing_return_help(body: List[Ast.Stmt], type_name: String) -> String
  if !contains_return?(body)
    return "end the function with a value of type #{type_name}"
  elsif body.size == 0
    return ""
  end

  last = body[body.size - 1]
  case last
    Ast.Stmt.If(node) -> if_help(node, type_name)
    Ast.Stmt.While(_) -> loop_help(type_name)
    Ast.Stmt.For(_) -> loop_help(type_name)
    Ast.Stmt.Case(_) ->
      "every arm of the last \"case\" must end with a value or a return, or give #{type_name} after it"
    _ -> ""
  end
end

## The help of CHECK-MISSING-RETURN for a block: what its last `if` lacks, when it ends with one. When every path ends
## with a value already, the block could be Void, where the last `if` or `case` is a statement.
def block_return_help(body: List[Ast.Stmt], type_name: String) -> String
  general = "end the block with an expression, or return a value on every path"
  return general if body.empty?

  if block_returns?(Ast.tail_returns(body, true))
    return "write return with a value in every branch: this block may give none, so only a return gives its value here"
  end

  case body[body.size - 1]
    Ast.Stmt.If(node) -> if_help(node, type_name)
    _ -> general
  end
end

## The spans of the expressions at the end of each path of the statements.
def last_values(statements: List[Ast.Stmt]) -> List[Source.Span]
  return [] if statements.empty?

  case statements[statements.size - 1]
    Ast.Stmt.Expression(node) -> [Ast.expr_span(node.value)]
    Ast.Stmt.If(node) ->
      bodies = node.branches.map { |branch: Ast.IfBranch| branch.body }.push(node.else_body.unwrap_or([]))
      bodies.flat_map(&last_values)
    Ast.Stmt.Case(node) -> node.arms.flat_map { |arm: Ast.CaseArm| last_values(arm.body) }
    _ -> []
  end
end

## The help of CHECK-MISSING-RETURN for a loop at the end of the body.
def loop_help(type_name: String) -> String
  "a loop gives no value; end the function with a value of type #{type_name} after it"
end

## The message of CHECK-CAPTURED-ASSIGNMENT. A template is a block of its function (eag.agc), so two assignments get a
## message of their own: a block of a tag that writes the output, and a tag that assigns a variable of the function.
def captured_message(name: String, capture: State.Capture) -> String
  if name == Ast.EAG_PIECES
    return "a block in a template cannot write output"
  elsif template_block?(capture)
    return "a template cannot assign \"#{name}\", a variable of the function"
  end

  "a block cannot assign to \"#{name}\", which belongs to the enclosing code"
end

## The help of CHECK-CAPTURED-ASSIGNMENT: a for loop can assign.
def captured_help(name: String, capture: State.Capture) -> String
  return "compute it before the template, or use a new name inside it" if template_block?(capture)

  element = "x"
  if capture.params.size == 1 and capture.params[0].name != "_"
    element = capture.params[0].name
  end

  path = ""
  case capture.each_receiver
    some(receiver) -> path = path_text(receiver)
    none -> path = path
  end

  if name == Ast.EAG_PIECES
    shown = "xs"
    if path != "" and path.length <= 40
      shown = path
    end

    return "a block cannot write the output of a template: use a for loop, for #{element} in #{shown} ... end"
  end

  if path != "" and path.length <= 40
    return "blocks capture values; use a for loop, which can assign \"#{name}\": for #{element} in #{path} ... end"
  end

  (
    "blocks capture values; use a for loop, which can assign \"#{name}\": for #{element} in xs ... end, " +
    "or build it with xs.reduce(#{name}) do |acc, #{element}| ... end"
  )
end

## True for a call of `error` or `none`, which take their type from the context.
def error_call?(expr: Ast.Expr) -> Bool
  case expr
    Ast.Expr.Call(node) -> node.name == "error" or node.name == "none"
    _ -> false
  end
end

private

# Whether the block is the one that holds a template.
def template_block?(capture: State.Capture) -> Bool
  capture.params.size == 1 and capture.params[0].name == Ast.EAG_SEED
end

def fix_text(word: String) -> String = "remove this statement, or move it before the #{word}"

def returns?(statement: Ast.Stmt) -> Bool
  case statement
    Ast.Stmt.Return(_) -> true
    Ast.Stmt.If(node) -> if_returns?(node)
    Ast.Stmt.Case(node) -> node.arms.all? do |arm: Ast.CaseArm| block_returns?(arm.body) end
    _ -> false
  end
end

def block_ends?(statements: List[Ast.Stmt]) -> Bool
  return false if statements.size == 0

  ends?(statements[statements.size - 1])
end

# An if ends on every path when it has an else and every branch ends.
def if_ends?(node: Ast.IfStmt) -> Bool
  case node.else_body
    some(body) -> block_ends?(body) and node.branches.all? do |branch: Ast.IfBranch| block_ends?(branch.body) end
    none -> false
  end
end

# An if returns on every path when it has an else and every branch returns.
def if_returns?(node: Ast.IfStmt) -> Bool
  case node.else_body
    some(body) -> block_returns?(body) and node.branches.all? do |branch: Ast.IfBranch| block_returns?(branch.body) end
    none -> false
  end
end

def contains_return?(statements: List[Ast.Stmt]) -> Bool
  statements.any? do |statement: Ast.Stmt| holds_return?(statement) end
end

def holds_return?(statement: Ast.Stmt) -> Bool
  case statement
    Ast.Stmt.Return(_) -> true
    Ast.Stmt.If(node) -> if_holds_return?(node)
    Ast.Stmt.While(node) -> contains_return?(node.body)
    Ast.Stmt.For(node) -> contains_return?(node.body)
    Ast.Stmt.Case(node) -> node.arms.any? do |arm: Ast.CaseArm| contains_return?(arm.body) end
    _ -> false
  end
end

def if_holds_return?(node: Ast.IfStmt) -> Bool
  return true if node.branches.any? do |branch: Ast.IfBranch| contains_return?(branch.body) end

  case node.else_body
    some(body) -> contains_return?(body)
    none -> false
  end
end

def if_help(node: Ast.IfStmt, type_name: String) -> String
  if node.guard
    return "the last statement is a guard, which returns only when its condition holds; give #{type_name} after it"
  end

  case node.else_body
    some(_) -> "every branch of the last \"if\" must end with a value or a return, or give #{type_name} after it"
    none -> "the last \"if\" has no \"else\"; add an \"else\" that gives #{type_name}, or give it after the \"if\""
  end
end

# A name or a chain of field accesses as text (a.b.c), or "" for any other expression.
def path_text(expr: Ast.Expr) -> String
  case expr
    Ast.Expr.Name(node) -> node.name
    Ast.Expr.FieldAccess(node) -> field_path(node)
    Ast.Expr.Typed(node) -> path_text(node.target)
    _ -> ""
  end
end

def field_path(node: Ast.FieldAccess) -> String
  return "" if node.safe.some?

  target = path_text(node.target)
  return "" if target == ""

  "#{target}.#{node.name}"
end

def error_returns?(statements: List[Ast.Stmt]) -> Bool
  statements.any? do |statement: Ast.Stmt| returns_error?(statement) end
end

def returns_error?(statement: Ast.Stmt) -> Bool
  case statement
    Ast.Stmt.Return(node) -> returned_error?(node)
    Ast.Stmt.If(node) -> if_returns_error?(node)
    Ast.Stmt.While(node) -> error_returns?(node.body)
    Ast.Stmt.For(node) -> error_returns?(node.body)
    Ast.Stmt.Case(node) -> node.arms.any? do |arm: Ast.CaseArm| error_returns?(arm.body) end
    _ -> false
  end
end

def returned_error?(node: Ast.Return) -> Bool
  case node.value
    some(value) -> error_call?(value)
    none -> false
  end
end

def if_returns_error?(node: Ast.IfStmt) -> Bool
  return true if node.branches.any? do |branch: Ast.IfBranch| error_returns?(branch.body) end

  case node.else_body
    some(body) -> error_returns?(body)
    none -> false
  end
end
