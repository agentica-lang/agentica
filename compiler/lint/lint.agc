## `agentica lint` as a stage: the text of one file in, the suggestions of the style guide out, or the first lexer or
## parser diagnostic. The file is only lexed and parsed, so the rules read the syntax tree and no types: a rule that
## needs a type to be sure does not exist here. Every rule is a function of rule_*.agc; this file walks the tree once
## and gives each node to them. A module block is walked as its file is, with its own functions in reach too; a host
## module has no code of its own and is not read.
##
## The walk uses a worklist, as ast_walk.agc does, and tells each node two things the rules need from above: whether it
## is below a loop of the same function body, and whether it is the first operand of a pipe, of a `+` chain or of a
## plain call (the expression above it speaks for the whole chain).

import Diag from "../diagnostics/diagnostic"
import Problems from "../diagnostics/problem"
import Declarations from "../modules/declarations"
import Ast from "../syntax/ast"
import Walk from "../syntax/ast_walk"
import Lexer from "../syntax/lexer"
import Parser from "../syntax/parser"
import Decls from "rule_decl"
import Exprs from "rule_expr"
import Kinds from "rule_kind"
import Qualified from "rule_qualified"
import Stmts from "rule_stmt"
import Shape from "shape"

## The suggestions for the text of `file`, in source order, or the first lexer or parser diagnostic.
def check(file: String, text: String) -> Diag.Outcome[List[Problems.Problem]]
  case Lexer.lex(text)
    Diag.Outcome.Failed(problem) -> Diag.Outcome.Failed(problem)
    Diag.Outcome.Done(tokens) ->
      case Parser.parse(tokens, 0)
        Diag.Outcome.Failed(problem) -> Diag.Outcome.Failed(problem)
        Diag.Outcome.Done(program) -> Diag.Outcome.Done(of_program(file, program))
      end
  end
end

private

# A node and what the walk knows of its place.
struct Item
  node: Walk.Node
  path: List[Int]
  chained: Bool
end

# What the walk of some roots found: suggestions, and the qualified names and the kind literals it saw.
struct Scan
  found: List[Problems.Problem]
  mentions: List[Qualified.Mention]
  kinds: List[Kinds.Seen]
end

def of_program(file: String, program: Ast.Program) -> List[Problems.Problem]
  found: List[Problems.Problem] = []
  mentions: List[Qualified.Mention] = []
  kinds: List[Kinds.Seen] = []
  imports = Declarations.imports_of(program.declarations)
  blocks = Declarations.modules_of(program.declarations)
  aliases = module_aliases(imports, blocks)
  shared = function_names(program.declarations)
  walked = blocks.select do |block: Ast.ModuleDecl| !block.host end
  scopes = [program.declarations].concat(walked.map do |block: Ast.ModuleDecl| block.declarations end)
  for declarations in scopes
    functions = shared.union(function_names(declarations))
    for decl in declarations
      scan = scan_decl(file, decl, aliases, functions)
      found = found.concat(Decls.suggestions(file, decl)).concat(scan.found)
      mentions = mentions.concat(scan.mentions)
      kinds = kinds.concat(scan.kinds)
    end
  end

  repeated = Qualified.suggestions(file, mentions, imports, declared_names(program.declarations, blocks))
  found = found.concat(repeated).concat(Kinds.suggestions(file, kinds))

  found.sort_by do |suggestion: Problems.Problem| suggestion.span.start.offset end
end

# The names whose functions are written `Name.function`: the import aliases (`import Paths from "..."`) and the module
# blocks of the file.
def module_aliases(imports: List[Ast.ImportDecl], blocks: List[Ast.ModuleDecl]) -> Set[String]
  aliases = imports.flat_map do |node: Ast.ImportDecl| node.alias.to_a end
  Set.new(aliases.concat(blocks.map do |block: Ast.ModuleDecl| block.name end))
end

# The names that the file and its blocks declare, those of the blocks included.
def declared_names(declarations: List[Ast.Decl], blocks: List[Ast.ModuleDecl]) -> Set[String]
  inner = blocks.flat_map do |block: Ast.ModuleDecl| block.declarations end
  Set.new(declarations.concat(inner).map do |decl: Ast.Decl| Declarations.name_of(decl) end)
end

# The names that a call by its bare name reaches among the declarations: their functions, `export` or not, and the
# names imported by name (`import {select as pick}` binds pick). The linker sends a piped bare name to them before
# methods.
def function_names(declarations: List[Ast.Decl]) -> Set[String]
  found: Set[String] = Set.new([])
  for decl in declarations
    case Declarations.unwrap(decl)
      Ast.Decl.Function(node) -> found = found.add(node.name)
      Ast.Decl.Import(node) ->
        for imported in node.names
          found = found.add(imported.local)
        end

      _ -> next
    end
  end

  found
end

# The walk of a function body or of the value of a constant, `export` or not.
def scan_decl(file: String, decl: Ast.Decl, aliases: Set[String], functions: Set[String]) -> Scan
  case decl
    Ast.Decl.Export(node) -> scan_decl(file, node.declaration, aliases, functions)
    Ast.Decl.Function(node) ->
      roots = node.body.map do |stmt: Ast.Stmt| Walk.Node.Stmt(stmt) end
      scan(file, roots, function_locals(node, roots, aliases), aliases, functions)
    Ast.Decl.Constant(node) -> scan(file, [Walk.Node.Expr(node.value)], Stmts.Locals(origins: {}), aliases, functions)
    _ -> Scan(found: [], mentions: [], kinds: [])
  end
end

def scan(
  file: String,
  roots: List[Walk.Node],
  locals: Stmts.Locals,
  aliases: Set[String],
  functions: Set[String],
) -> Scan
  found: List[Problems.Problem] = []
  mentions: List[Qualified.Mention] = []
  kinds: List[Kinds.Seen] = []
  work: List[Item] = roots.map do |node: Walk.Node| Item(node: node, path: [], chained: false) end
  at = 0
  while at < work.size
    item = work[at]
    at += 1
    for suggestion in suggestions(file, item, locals, aliases, functions)
      found = found.push(suggestion)
    end

    for mention in Qualified.mentions(item.node)
      mentions = mentions.push(mention)
    end

    case item.node
      Walk.Node.Expr(expr) -> kinds = kinds.concat(Kinds.seen(expr, functions))
      Walk.Node.Stmt(_) -> kinds = kinds
    end

    for child in children(item, aliases)
      work = work.push(child)
    end
  end

  Scan(found: found, mentions: mentions, kinds: kinds)
end

def suggestions(
  file: String,
  item: Item,
  locals: Stmts.Locals,
  aliases: Set[String],
  functions: Set[String],
) -> List[Problems.Problem]
  case item.node
    Walk.Node.Expr(expr) -> Exprs.suggestions(file, expr, item.chained, aliases, functions)
    Walk.Node.Stmt(stmt) -> Stmts.suggestions(file, stmt, item.path, locals)
  end
end

# The children of the item, each with its place. The template of an `<<~EAG` literal is code the parser made, not code
# the author wrote, so it is not walked.
def children(item: Item, aliases: Set[String]) -> List[Item]
  return [] if template?(item.node)

  looped = path_below(item)
  out: List[Item] = []
  for kid in Walk.children(item.node)
    out = out.push(Item(node: kid, path: looped, chained: out.size == 0 and continues?(item, kid, aliases)))
  end

  out
end

def template?(node: Walk.Node) -> Bool
  case node
    Walk.Node.Expr(Ast.Expr.EagLit(_)) -> true
    _ -> false
  end
end

# The loops that the children of the item sit in: a `for` or `while` adds its id, a block starts again. A
# `comptime for` is no loop at run time.
def path_below(item: Item) -> List[Int]
  case item.node
    Walk.Node.Stmt(Ast.Stmt.For(loop)) ->
      return item.path if loop.compile_time

      item.path.push(loop.id)
    Walk.Node.Stmt(Ast.Stmt.While(loop)) -> item.path.push(loop.id)
    Walk.Node.Expr(Ast.Expr.BlockLit(_)) -> []
    _ -> item.path
  end
end

# Whether `first`, the first child of the item, is the first operand of a chain that the item continues: the value a
# pipe passes on, the left side of a `+`, the first argument of a step that is a step too (a nest, Exprs.step?), or a
# method call that is the receiver of a method call or a field (the last link judges the chain, Exprs.lambda_steps, and
# walks through method calls only, so a field inside the chain judges the part below it on its own). Only a child of
# the same chain counts: in `(a + b.to_s) |> f()` and in `a |> f() + "x"` the child is a chain of the other kind, which
# nobody has judged yet. A `try` that wraps a pipe is part of it when the `try` is; a `+` does not look through a `try`
# (Shape.plus_operands), so the `+` inside is its own chain.
def continues?(item: Item, first: Walk.Node, aliases: Set[String]) -> Bool
  kind = chain_kind(item.node, aliases)
  inner = chain_kind(first, aliases)
  return inner == "method" if kind == "method" or kind == "field"
  return false if kind == "" or kind != inner

  case item.node
    Walk.Node.Expr(Ast.Expr.Try(_)) -> item.chained
    _ -> true
  end
end

# "pipe" for a piped call, "nest" for a call that is a step, "plus" for a `+`, "pipe" for a `try` around a piped call,
# "method" for a method call and "field" for a name without arguments, whose receiver is the link before it, and "" for
# anything else: a builtin call breaks a nest, so `puts(f(g(h(x))))` is judged at `f`.
def chain_kind(node: Walk.Node, aliases: Set[String]) -> String
  case node
    Walk.Node.Expr(Ast.Expr.Call(call)) ->
      if call.piped
        return "pipe"
      elsif Exprs.step?(call, aliases)
        return "nest"
      end

      ""
    Walk.Node.Expr(Ast.Expr.Binary(binary)) ->
      return "plus" if binary.op == "plus"

      ""
    Walk.Node.Expr(Ast.Expr.Try(wrapper)) ->
      return "pipe" if chain_kind(Walk.Node.Expr(wrapper.operand), aliases) == "pipe"

      ""
    Walk.Node.Expr(Ast.Expr.MethodCall(_)) -> "method"
    Walk.Node.Expr(Ast.Expr.FieldAccess(_)) -> "field"
    _ -> ""
  end
end

# Where each name of a function was set (Stmts.Origin): the parameters first, then every binding with the loops around
# it. The walk gives each binding its place, as the main walk does.
def function_locals(decl: Ast.FunctionDecl, roots: List[Walk.Node], aliases: Set[String]) -> Stmts.Locals
  origins: Map[String, List[Stmts.Origin]] = {}
  for param in decl.params
    origin = Stmts.Origin(offset: -1, path: [], string: param.type.name == "String")
    origins = origins.put(param.name, origins.get(param.name, []).push(origin))
  end

  work: List[Item] = roots.map do |node: Walk.Node| Item(node: node, path: [], chained: false) end
  at = 0
  while at < work.size
    item = work[at]
    at += 1
    case item.node
      Walk.Node.Stmt(Ast.Stmt.Binding(binding)) ->
        origin = Stmts.Origin(offset: binding.span.start.offset, path: item.path, string: string_binding?(binding))
        origins = origins.put(binding.name, origins.get(binding.name, []).push(origin))

      _ -> origins = origins
    end

    for child in children(item, aliases)
      work = work.push(child)
    end
  end

  Stmts.Locals(origins: origins)
end

def string_binding?(binding: Ast.Binding) -> Bool
  case binding.type
    some(declared) -> declared.name == "String"
    none -> Shape.text?(binding.value)
  end
end
