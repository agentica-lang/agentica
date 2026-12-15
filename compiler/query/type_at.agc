## `agentica type-at` as a stage (docs/grammar/06b-builtins.md): a linked and checked program and a position in
## its root file in, the type of the innermost expression there and its definition out, or QUERY-NO-EXPRESSION.
##
## A position must be on a token: a blank between tokens, a comment, the end of a line and anything past the end of the
## text hold no expression, even inside the span of one. A local (a parameter, a binding, a loop variable or a pattern
## name) is answered with its type and a definition at its binding, on a use of the name and on the binding itself; so
## is the name of a named argument at a call of a function of the program, as the parameter it fills
## (query/named_args.agc). The name of a type in an annotation or a type argument (`Point`, `Models.User`, `List`) is
## answered with the kind `type`.

import Model from "../catalog/builtin_model"
import CatalogJson from "../catalog/catalog_json"
import State from "../check/check_state"
import Checker from "../check/checker"
import Diag from "../diagnostics/diagnostic"
import Linker from "../modules/linker"
import Ast from "../syntax/ast"
import Lexer from "../syntax/lexer"
import Source from "../syntax/source"
import Token from "../syntax/token"
import T from "../syntax/types"
import At from "at"
import Definitions from "definitions"
import Locals from "locals"
import NamedArgs from "named_args"
import Position from "query_position"
import Sites from "sites"

## What a position is on. `kind` is `builtin` when the position is on the name of a builtin (`split` in
## `xs.split(",")`, `puts`), `type` when it is on the name of a type in an annotation or a type argument, `name` when
## it is on another name (a variable, a function named, the name of a field or method after the dot, the name where a
## local is bound) and `expression` otherwise; `span` is always the whole expression, so on the name of a field access
## it is the whole access, and the name alone on a local or a type (the qualified name for `Models.User`). `text` is
## the source text of `span`, `type` the type as the root file writes it (the written name for a `type` answer), and
## `definition` the declaration of what the expression names, the binding of a local, or the struct, enum or alias of
## a type (none for a builtin type). `builtin` is the catalog row of a `builtin` answer, which has no definition.
struct Answer
  kind: String
  span: Source.Span
  text: String
  type: String
  definition: Optional[Definitions.Definition]
  builtin: Optional[Model.Builtin]
end

## The answer for `asked`, a position in the root file of `linked` (checked as `checked`), or QUERY-NO-EXPRESSION.
def answer(linked: Linker.Linked, checked: Checker.Checked, asked: Position.Asked) -> Diag.Outcome[Answer]
  case Position.locate(linked.modules[0].text, asked.line, asked.column)
    Position.Located.Outside(span) -> nothing(asked, span)
    Position.Located.At(offset) -> answer_at(At.focus(linked, offset), checked, asked, offset)
  end
end

## The names the root file writes for the types of other files and of std/ modules (`Linker.written_prefixes`).
def written_prefixes(linked: Linker.Linked) -> Map[String, String]
  Linker.written_prefixes(linked.modules, linked.modules[0])
end

## The file of the definition of `answered`; "" when the answer has none.
def definition_file(answered: Answer) -> String
  case answered.definition
    some(definition) -> definition.file
    none -> ""
  end
end

## Whether some token of the text holds the character at `offset`. Line breaks and the end are tokens that hold
## nothing.
def on_token?(text: String, offset: Int) -> Bool = kind_at(text, offset) != ""

private

# The characters of a name written in front of the parenthesis of a call: a name, a dot between a module and its
# member, and the ? or ! that ends a name.
HEAD_CHARS = Set.new("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.?!".split(""))

# The characters that a type name can start with.
CAPITALS = Set.new("ABCDEFGHIJKLMNOPQRSTUVWXYZ".split(""))

# The longest name a call head is read from, in characters.
HEAD_LIMIT = 128

# The answer at `offset`, a character of the root file; the first module of `linked` is the one that holds it.
def answer_at(
  linked: Linker.Linked,
  checked: Checker.Checked,
  asked: Position.Asked,
  offset: Int,
) -> Diag.Outcome[Answer]
  module = linked.modules[0]
  here = Position.character(offset, asked.line, asked.column)
  token = kind_at(module.text, offset)
  return nothing(asked, here) if token == ""

  # A local comes first: on the name of a binding, the innermost expression would be the one around it.
  case Locals.find(module, checked.bound, offset)
    some(local) ->
      return nothing(asked, here) if local.local.kind == "discard"

      Diag.Outcome.Done(local_answer(linked, module, local))
    none ->
      case NamedArgs.at(linked.modules, checked.slots, checked.bound, offset)
        some(named) ->
          return Diag.Outcome.Done(
            local_answer(linked, named.module, Locals.Found(local: named.local, site: named.site)),
          )
        none -> module = module
      end

      case imported_answer(linked, offset)
        some(found) -> return Diag.Outcome.Done(found)
        none -> module = module
      end

      if token == "name" and attribute_line?(module.text, offset)
        found = attribute_answer(linked, checked, offset)
        return Diag.Outcome.Done(found[0]) if found.size > 0
      end

      # A type is before the expressions: the parameters of a block are inside the block, which holds the position.
      if type_token?(module.text, token, offset)
        found = type_answer(linked, checked, offset)
        return Diag.Outcome.Done(found[0]) if found.size > 0
      end

      expression_answer(linked, checked, asked, offset, here)
  end
end

# The kind of the token that holds the character at `offset`; "" for none, a line break and the end included.
def kind_at(text: String, offset: Int) -> String
  case Lexer.lex(text)
    Diag.Outcome.Failed(_) -> ""
    Diag.Outcome.Done(tokens) ->
      for token in tokens
        if token.span.start.offset > offset
          return ""
        elsif token.kind != "NL" and token.kind != "eof" and At.holds?(token.span, offset)
          return token.kind
        end
      end

      ""
  end
end

# The answer on a name that an import gives the root file: an alias in its import line or written before a dot
# (`Store` of `Store.size()`) is the imported file, and a name of an import list in its line is what it selects.
def imported_answer(linked: Linker.Linked, offset: Int) -> Optional[Answer]
  module = linked.modules[0]
  tokens = name_tokens(module.text, offset)
  return none if tokens.size == 0

  at = tokens[0]
  name = at.lexeme
  imports = file_imports(linked)
  for node in imports
    return imported_name(linked, node, at) if At.holds?(node.span, offset) and node.alias.unwrap_or("") != name
  end

  in_line = imports.any? do |node: Ast.ImportDecl| At.holds?(node.span, offset) end
  return none if !in_line and (tokens.size < 2 or tokens[1].kind != "dot")

  target = module.aliases.get(name)
  return none if target.none?

  written = imports.filter do |node: Ast.ImportDecl| node.alias.unwrap_or("") == name end
  return none if written.size == 0

  line = "import #{name} from \"#{written[0].path}\""
  for other in linked.modules
    if other.key == target.unwrap! and other.block == ""
      return some(token_answer("module", at, Definitions.of_module(other, name, line)))
    end
  end

  none
end

# The imports of the file that holds the root module, which is the root itself or one of its module blocks.
def file_imports(linked: Linker.Linked) -> List[Ast.ImportDecl]
  home = Linker.home_key(linked.modules[0])
  imports: List[Ast.ImportDecl] = []
  for module in linked.modules
    if module.block == "" and Linker.home_key(module) == home
      for declaration in module.parsed.declarations
        case declaration
          Ast.Decl.Import(node) -> imports = imports.push(node)
          _ -> next
        end
      end
    end
  end

  imports
end

# The token of a name that holds `offset` and the token after it, or none when the position is on no name. A name after
# a dot is a member, never an alias.
def name_tokens(text: String, offset: Int) -> List[Token.Token]
  case Lexer.lex(text)
    Diag.Outcome.Failed(_) -> []
    Diag.Outcome.Done(tokens) ->
      for at in 0...tokens.size
        if At.holds?(tokens[at].span, offset)
          return [] if tokens[at].kind != "name" and tokens[at].kind != "type-name"
          return [] if at > 0 and tokens[at - 1].kind == "dot"

          return tokens.drop(at).take(2)
        end
      end

      []
  end
end

# The name of the import list of `node` that `at` is: its definition is the one of the name in code.
def imported_name(linked: Linker.Linked, node: Ast.ImportDecl, at: Token.Token) -> Optional[Answer]
  for entry in node.names
    if At.holds?(entry.span, at.span.start.offset) or At.holds?(entry.local_span, at.span.start.offset)
      linked_name = linked.modules[0].named.get(entry.local)
      return none if linked_name.none?

      case Definitions.of_name(linked.modules, linked_name.unwrap!)
        some(definition) -> return some(token_answer("name", at, definition))
        none -> return none
      end
    end
  end

  none
end

# An answer on the one token `at`, which has no type.
def token_answer(kind: String, at: Token.Token, definition: Definitions.Definition) -> Answer
  Answer(kind: kind, span: at.span, text: at.lexeme, type: "", definition: some(definition), builtin: none)
end

# The name of a type that holds the position, as the sites of query/sites.agc list it. The checker has no part in it,
# so a type in a function that failed to check is answered too.
def type_answer(linked: Linker.Linked, checked: Checker.Checked, offset: Int) -> List[Answer]
  module = linked.modules[0]
  sites = Sites.of_types(module, checked, Sites.known(linked.modules))
  case Sites.innermost(sites, offset)
    none -> []
    some(site) ->
      text = source_text(module.text, site.reach)
      [
        Answer(
          kind: "type",
          span: site.reach,
          text: text,
          type: text,
          definition: Definitions.of_name(linked.modules, site.target.name),
          builtin: none,
        ),
      ]
  end
end

# Whether the line of `offset` is an attribute: its first character that is not a space is `@`.
def attribute_line?(text: String, offset: Int) -> Bool
  at = offset
  while at > 0 and text.at(at - 1) != "\n"
    at -= 1
  end

  while at < offset and text.at(at) == " "
    at += 1
  end

  text.at(at) == "@"
end

# A derivation group in an attribute (`row` of `@Derive(Orm.row)` or of `@Derivation(row)`), as the sites of
# query/sites.agc list it: the first function of the group.
def attribute_answer(linked: Linker.Linked, checked: Checker.Checked, offset: Int) -> List[Answer]
  module = linked.modules[0]
  sites = Sites.of_module(module, checked, Sites.known(linked.modules), "").filter do |site: Sites.Site|
    site.kind == "attribute"
  end

  case Sites.innermost(sites, offset)
    none -> []
    some(site) ->
      [
        Answer(
          kind: "name",
          span: site.span,
          text: source_text(module.text, site.span),
          type: "",
          definition: Definitions.of_name(linked.modules, site.target.name),
          builtin: none,
        ),
      ]
  end
end

# Whether the token at `offset` may be in the name of a type: a type name, or the dot of `Models.User`, which is
# followed by a name that starts with a capital. The dot of a call (`Models.total`) needs no scan of the sites.
def type_token?(text: String, token: String, offset: Int) -> Bool
  return true if token == "type-name"

  token == "dot" and offset + 1 < text.length and CAPITALS.include?(text.at(offset + 1))
end

def expression_answer(
  linked: Linker.Linked,
  checked: Checker.Checked,
  asked: Position.Asked,
  offset: Int,
  here: Source.Span,
) -> Diag.Outcome[Answer]
  case At.innermost(linked.modules[0], checked.types, offset)
    none -> nothing(asked, here)
    some(expr) -> Diag.Outcome.Done(found(linked, checked, expr, offset))
  end
end

# A local of `holder`, on a use or on its binding in the root file: `span` is the name there, and the definition is the
# binding.
def local_answer(linked: Linker.Linked, holder: Linker.LinkedModule, at: Locals.Found) -> Answer
  type = T.to_text_as(at.local.type, written_prefixes(linked))
  Answer(
    kind: "name",
    span: at.site,
    text: source_text(linked.modules[0].text, at.site),
    type: type,
    definition: some(Definitions.of_local(holder, at.local, type)),
    builtin: none,
  )
end

def nothing(asked: Position.Asked, span: Source.Span) -> Diag.Outcome[Answer]
  Diag.Outcome.Failed(Position.no_expression(asked, span))
end

def found(linked: Linker.Linked, checked: Checker.Checked, expr: Ast.Expr, offset: Int) -> Answer
  module = linked.modules[0]
  span = Ast.expr_span(expr)
  definition = Definitions.of_expr(linked.modules, checked.types, checked.resolved, expr)
  kind = "expression"
  builtin: Optional[Model.Builtin] = none
  if on_name?(expr, module.text, offset)
    kind = "name"
    builtin = builtin_of(checked, expr, definition)
  end

  case builtin
    some(_) -> kind = "builtin"
    none -> kind = kind
  end

  Answer(
    kind: kind,
    span: span,
    text: source_text(module.text, span),
    type: T.to_text_as(checked.types[Ast.expr_id(expr)], written_prefixes(linked)),
    definition: definition,
    builtin: builtin,
  )
end

# The public builtin that a call, a method call or a field access that names a method names, or
# `none`. An expression that has a definition names a declaration of the program, never a builtin.
def builtin_of(
  checked: Checker.Checked,
  expr: Ast.Expr,
  definition: Optional[Definitions.Definition],
) -> Optional[Model.Builtin]
  case definition
    some(_) -> none
    none ->
      case expr
        Ast.Expr.Call(node) -> public(node.name)
        Ast.Expr.MethodCall(node) -> resolved(checked, node.id)
        Ast.Expr.FieldAccess(node) -> resolved(checked, node.id)
        _ -> none
      end
  end
end

# The builtin that the checker resolved the method call or field access `id` to. `to_s`, `inspect` and a receiver
# that stays as it is resolve to no catalog row.
def resolved(checked: Checker.Checked, id: Int) -> Optional[Model.Builtin]
  found = checked.resolved.get(id)
  return none if found.none?

  case found.unwrap!
    State.Resolved.Call(name, _) -> public(name)
    _ -> none
  end
end

def public(name: String) -> Optional[Model.Builtin]
  entry = CatalogJson.public(name)
  return some(entry.unwrap!) if entry.ok?

  none
end

# The text of a span; empty when the span does not lie in the text.
def source_text(text: String, span: Source.Span) -> String
  size = span.stop.offset - span.start.offset
  return "" if span.start.offset < 0 or size < 0 or span.stop.offset > text.length

  text.slice(span.start.offset, size)
end

# Whether the position is on a name: an expression that is a name, or the name part of one that has a name in it.
def on_name?(expr: Ast.Expr, text: String, offset: Int) -> Bool
  case expr
    Ast.Expr.Name(_) -> true
    Ast.Expr.ConstRef(_) -> true
    Ast.Expr.TypeName(_) -> true
    Ast.Expr.FunctionRef(_) -> true
    Ast.Expr.FieldAccess(node) -> At.holds?(node.name_span, offset)
    Ast.Expr.MethodCall(node) -> At.holds?(node.name_span, offset)
    Ast.Expr.Call(node) -> on_head?(text, node.span, offset)
    Ast.Expr.EnumConstructor(node) -> on_head?(text, node.span, offset)
    Ast.Expr.Construct(node) -> on_head?(text, node.span, offset)
    _ -> false
  end
end

# Whether `offset` is in the name that a call, a construction or a variant starts with (`Models.total(x)`).
def on_head?(text: String, span: Source.Span, offset: Int) -> Bool
  start = span.start.offset
  size = span.stop.offset - start
  if size > HEAD_LIMIT
    size = HEAD_LIMIT
  end

  return false if start < 0 or size <= 0 or start + size > text.length

  head = 0
  written = text.slice(start, size)
  while head < size and HEAD_CHARS.include?(written.at(head))
    head += 1
  end

  start <= offset and offset < start + head
end
