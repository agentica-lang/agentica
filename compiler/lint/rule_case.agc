## LINT-OPTIONAL-TO-A: a `case` with the two arms `some(name) -> [name]` and `none -> []`, in either order, which is
## `value.to_a` written by hand. Any other arm, a guard or a third arm is a different case: no suggestion.

import Problems from "../diagnostics/problem"
import Ast from "../syntax/ast"
import Rules from "rules"
import Shape from "shape"

## The suggestion for a `case`, a statement or a value, or none. A name as the value of the case is in the help.
def suggestions(file: String, node: Ast.CaseStmt) -> List[Problems.Problem]
  return [] if node.arms.size != 2

  first = arm_kind(node.arms[0])
  second = arm_kind(node.arms[1])
  return [] if first == "" or first == second or second == ""

  [Rules.at(file, rule_for(node.value), node.span)]
end

private

def rule_for(subject: Ast.Expr) -> Rules.Rule
  case Shape.read_name(subject)
    some(name) -> Rules.OPTIONAL_TO_A.with(help: "write `#{name}.to_a`")
    none -> Rules.OPTIONAL_TO_A
  end
end

# "some" for `some(name) -> [name]`, "none" for `none -> []`, "" for any other arm, or one with a guard.
def arm_kind(arm: Ast.CaseArm) -> String
  return "" if arm.guard.some?

  case list_of(arm.body)
    none -> ""
    some(list) -> pattern_kind(arm.pattern, list.elements)
  end
end

def pattern_kind(pattern: Ast.Pattern, items: List[Ast.Expr]) -> String
  case pattern
    Ast.Pattern.Variant(node) ->
      return "" if node.enum_name != "Optional"
      return "none" if node.variant_name == "None" and items.size == 0

      if node.variant_name == "Some" and node.slots.size == 1 and items.size == 1
        case node.slots[0]
          Ast.Slot.Bind(name, _) -> return "some" if Shape.read_name(items[0]) == some(name)
          _ -> return ""
        end
      end

      ""
    _ -> ""
  end
end

# The list that is the whole body of an arm: one expression, written as the arm's value (an explicit `return` is not).
def list_of(body: List[Ast.Stmt]) -> Optional[Ast.ListLit]
  return none if body.size != 1

  case body[0]
    Ast.Stmt.Expression(node) -> list_literal(node.value)
    Ast.Stmt.Return(node) ->
      return none if !node.implicit

      case node.value
        some(value) -> list_literal(value)
        none -> none
      end

    _ -> none
  end
end

def list_literal(expr: Ast.Expr) -> Optional[Ast.ListLit]
  case expr
    Ast.Expr.ListLit(node) -> some(node)
    _ -> none
  end
end
