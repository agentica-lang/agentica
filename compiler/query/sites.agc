## Where a module names a declaration (docs/grammar/06b-builtins.md, `agentica refs`): the name of a call, of a
## `&function` value, of a type in an annotation or a construction, of a struct field in a read, a construction or a
## `with`, of a variant in a constructor or a `case` pattern, of a module constant, and of a builtin. Each place is a
## Site with the Target it stands for.
##
## The linker already resolved every top-level name to the name of the linked program (`@N::name` outside the root
## file), so those names are compared as they are. A field is the pair of its struct and its name; the struct of a read
## is the type that the checker recorded for the target (`Checked.types`), and a method that resolved to a builtin is
## what `Checked.resolved` holds. No source text is matched except to find where a name is written, since the tree
## keeps the span of a whole call or pattern but not of its name. A local is not here: it needs the scopes of
## query/locals.agc.
##
## A module is walked once, with a worklist and no recursion, so a deep tree cannot reach the limit of VM calls.

import {RESERVED} from "../catalog/builtins"
import CatalogJson from "../catalog/catalog_json"
import State from "../check/check_state"
import Checker from "../check/checker"
import Linker from "../modules/linker"
import Ast from "../syntax/ast"
import Walk from "../syntax/ast_walk"
import Source from "../syntax/source"
import T from "../syntax/types"

## What a name stands for. `key` tells two targets apart (and is the whole identity); `kind` is `name` for a function,
## struct, enum, type alias, constant or builtin, `field` for a field of the struct `owner`, `variant` for a variant of
## the enum `owner`. `name` is the linked name, or the name of the field or the variant.
struct Target
  key: String
  kind: String
  owner: String
  name: String
end

## One place that names a Target. `kind` is `definition` (the name where the declaration writes it), `call`, `value`,
## `type`, `construct`, `read`, `pattern` or `attribute` (a derivation group in `@Derive(...)` or `@Derivation(...)`,
## which names each function of the group). `span` is the name alone (the last part of `Models.total`); `reach` is the
## whole written name, which a position selects. `function` is the name of the function the site is in, or "".
struct Site
  target: Target
  kind: String
  span: Source.Span
  reach: Source.Span
  function: String
end

## What the program declares: the linked names of the top-level declarations of every module, and the functions of
## each derivation group by the linked name of the group (the prefix of its module and the name in `@Derivation`), in
## the order of their module.
struct Known
  names: Set[String]
  groups: Map[String, List[String]]
end

## What the modules declare.
def known(modules: List[Linker.LinkedModule]) -> Known
  names: List[String] = []
  groups: Map[String, List[String]] = {}
  for module in modules
    for declaration in module.declarations
      names = names.concat(declaration_names(declaration))
      case declaration
        Ast.Decl.Function(node) ->
          for attribute in node.attributes
            if attribute.name == "Derivation" and attribute.args.size == 1
              key = module.prefix + attribute.args[0].name
              groups = groups.put(key, groups.get(key, []).push(node.name))
            end
          end

        _ -> next
      end
    end
  end

  Known(names: Set.new(names), groups: groups)
end

## The sites of `module`, in the order of the text, with those of other targets left out when `wanted` is a key.
def of_module(module: Linker.LinkedModule, checked: Checker.Checked, declared: Known, wanted: String) -> List[Site]
  scanned(module, checked, declared, wanted, false)
end

## The sites of kind `type` of `module`, in the order of the text: the names of types in annotations and as type
## arguments. Unlike `of_module`, the name of a builtin type is a site too, with the target `named("Int")`, so a query
## can answer on it.
def of_types(module: Linker.LinkedModule, checked: Checker.Checked, declared: Known) -> List[Site]
  scanned(module, checked, declared, "", true).filter do |site: Site| site.kind == "type" end
end

## The innermost site whose written name holds the character at `offset`: the shortest, and the first of two equal.
def innermost(sites: List[Site], offset: Int) -> Optional[Site]
  best: Optional[Site] = none
  best_size = -1
  for site in sites
    size = site.reach.stop.offset - site.reach.start.offset
    closer = best_size < 0 or size < best_size
    if closer and site.reach.start.offset <= offset and offset < site.reach.stop.offset
      best = some(site)
      best_size = size
    end
  end

  best
end

## The target of a name that is a top-level declaration (its linked name) or a builtin.
def named(name: String) -> Target = Target(key: "name|#{name}", kind: "name", owner: "", name: name)

## The target of the module block with the key `key` of its module, which an import list names: it has no linked name.
def block(key: String) -> Target = Target(key: "block|#{key}", kind: "block", owner: "", name: key)

## The target of the field or variant `name` of the struct or enum `owner` (a linked name); `kind` is `field` or
## `variant`.
def member(kind: String, owner: String, name: String) -> Target
  Target(key: "#{kind}|#{owner}|#{name}", kind: kind, owner: owner, name: name)
end

## The target of the imported name that the character at `offset` is on in the import lists of `module`: `make` or
## `create` of `import {make as create} from "models"`; or of the name of a re-export (`parse` of `export Url.parse`),
## which is the original declaration; a module block, which an import list binds as an alias, is a `block` target. An
## import is not a reference, but it names a declaration, which a query can select. `none` elsewhere, an alias import
## (`import Models from "models"`) included: it names a module.
def imported(module: Linker.LinkedModule, offset: Int) -> Optional[Target]
  for declaration in module.parsed.declarations
    case declaration
      Ast.Decl.Import(node) ->
        for entry in node.names
          on_name = holds?(entry.span, offset) or holds?(entry.local_span, offset)
          linked = module.named.get(entry.local)
          return some(named(linked.unwrap!)) if on_name and linked.some?

          inner = module.aliases.get(entry.local)
          return some(block(inner.unwrap!)) if on_name and inner.some?
        end

      Ast.Decl.Reexport(node) ->
        linked = module.reexported.get(node.name)
        return some(named(linked.unwrap!)) if holds?(node.name_span, offset) and linked.some?

      _ -> next
    end
  end

  none
end

## The places of `module` that name a declaration in an import list (`make` of `import {make as create} from "models"`,
## the exported name and not the alias) or in a re-export (`parse` of `export Url.parse`), of kind `import` and
## `export`. They are not in `of_module`, which a position selects from; `refs` adds them to the uses of the target.
def import_sites(module: Linker.LinkedModule) -> List[Site]
  out: List[Site] = []
  for declaration in module.parsed.declarations
    case declaration
      Ast.Decl.Import(node) ->
        for entry in node.names
          linked = module.named.get(entry.local)
          if linked.some?
            out = out.push(listed(named(linked.unwrap!), "import", entry.span))
          end

          inner = module.aliases.get(entry.local)
          if inner.some?
            out = out.push(listed(block(inner.unwrap!), "import", entry.span))
          end
        end

      Ast.Decl.Reexport(node) ->
        linked = module.reexported.get(node.name)
        if linked.some?
          out = out.push(listed(named(linked.unwrap!), "export", node.name_span))
        end

      _ -> next
    end
  end

  out
end

private

# The characters of a name written in the source: a name, a module alias, an enum, a variant.
NAME_CHARS = Set.new("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_?!".split(""))

# The longest dotted name read from the text, in characters.
HEAD_LIMIT = 128

# What the walk of a module knows: what the checker recorded, the linked names the program declares (a name that is
# none of these and no public builtin is not a declaration), `wanted`, the `key` of the one target to keep or "" to
# keep all, whether the name of a builtin type (`Int`, `List`) is a site too, the text of the module and the function
# the walk is in.
struct Scan
  types: List[T.Type]
  resolved: Map[Int, State.Resolved]
  declared: Set[String]
  groups: Map[String, List[String]]
  wanted: String
  builtin_types: Bool
  text: String
  function: String
end

def scanned(
  module: Linker.LinkedModule,
  checked: Checker.Checked,
  declared: Known,
  wanted: String,
  builtin_types: Bool,
) -> List[Site]
  scan = Scan(
    types: checked.types,
    resolved: checked.resolved,
    declared: declared.names,
    groups: declared.groups,
    wanted: wanted,
    builtin_types: builtin_types,
    text: module.text,
    function: "",
  )

  out: List[Site] = []
  for declaration in module.declarations
    out = out.concat(declaration_sites(scan, module.prefix, declaration))
  end

  distinct(out.sort_by do |site: Site| site.reach.start.offset end)
end

def declaration_names(declaration: Ast.Decl) -> List[String]
  case declaration
    Ast.Decl.Function(node) -> [node.name]
    Ast.Decl.Struct(node) -> [node.name]
    Ast.Decl.Enum(node) -> [node.name]
    Ast.Decl.TypeAlias(node) -> [node.name]
    Ast.Decl.Resource(node) -> [node.name]
    Ast.Decl.Constant(node) -> [node.name]
    Ast.Decl.Import(_) -> []
    Ast.Decl.Reexport(_) -> []
    Ast.Decl.Export(_) -> []
    Ast.Decl.Module(_) -> []
  end
end

# One name of an import list or a re-export: it has no function and its reach is its span.
def listed(target: Target, kind: String, span: Source.Span) -> Site
  Site(target: target, kind: kind, span: span, reach: span, function: "")
end

def holds?(span: Source.Span, offset: Int) -> Bool = span.start.offset <= offset and offset < span.stop.offset

# The same name written once is one site: a rewritten `x += 1` or a receiver may carry one span twice.
def distinct(sites: List[Site]) -> List[Site]
  out: List[Site] = []
  for site in sites
    last = out.size - 1
    same = last >= 0 and out[last].reach.start.offset == site.reach.start.offset
    if !(same and out[last].target.key == site.target.key and out[last].kind == site.kind)
      out = out.push(site)
    end
  end

  out
end

def declaration_sites(scan: Scan, prefix: String, declaration: Ast.Decl) -> List[Site]
  case declaration
    Ast.Decl.Function(node) ->
      groups = node.attributes.filter do |attribute: Ast.Attribute| attribute.name == "Derivation" end
      own = function_sites(scan.with(function: T.display_name(node.name)), node)
      attribute_sites(scan, groups, some(prefix)).concat(own)
    Ast.Decl.Struct(node) ->
      derived = node.attributes.filter do |attribute: Ast.Attribute| attribute.name == "Derive" end
      attribute_sites(scan, derived, none).concat(struct_sites(scan, node))
    Ast.Decl.Enum(node) -> enum_sites(scan, node)
    Ast.Decl.TypeAlias(node) ->
      head = defined(scan, named(node.name), node.name_span)
      head.concat(type_sites(scan, node.target, node.type_parameters))
    Ast.Decl.Resource(node) -> defined(scan, named(node.name), node.name_span)
    Ast.Decl.Constant(node) ->
      head = defined(scan, named(node.name), node.name_span).concat(optional_type_sites(scan, node.type, []))
      head.concat(walk(scan, [Walk.Node.Expr(node.value)]))
    Ast.Decl.Import(_) -> []
    Ast.Decl.Reexport(_) -> []
    Ast.Decl.Export(_) -> []
    Ast.Decl.Module(_) -> []
  end
end

# The result of an extern function with out parameters names its record, which the program never wrote: its span is
# the C result type, where the record's `result` field is defined, so it gives no site of its own.
def function_sites(scan: Scan, node: Ast.FunctionDecl) -> List[Site]
  out = defined(scan, named(node.name), node.name_span)
  if !record_result?(node)
    out = out.concat(type_sites(scan, node.result, node.type_parameters))
  end

  roots: List[Walk.Node] = node.body.map do |stmt: Ast.Stmt| Walk.Node.Stmt(stmt) end
  for param in node.params
    out = out.concat(type_sites(scan, param.type, node.type_parameters))
    case param.default
      some(value) -> roots = roots.push(Walk.Node.Expr(value))
      none -> roots = roots
    end
  end

  out.concat(walk(scan, roots))
end

# The record of an extern function (record_of) has the function's name span, which the function's definition takes. A
# type parameter of the struct stays as it is in a field (`value: T`): it names no declaration.
def struct_sites(scan: Scan, node: Ast.StructDecl) -> List[Site]
  out: List[Site] = []
  if node.record_of == ""
    out = defined(scan, named(node.name), node.name_span)
  end

  roots: List[Walk.Node] = []
  for field in node.fields
    out = out.concat(defined(scan, member("field", node.name, field.name), field.name_span))
    out = out.concat(type_sites(scan, field.type, node.type_parameters))
    case field.default
      some(value) -> roots = roots.push(Walk.Node.Expr(value))
      none -> roots = roots
    end
  end

  out.concat(walk(scan, roots))
end

# Whether the function is an extern function with out parameters, whose result is its record: one of its codes is a
# capital (Ast.Native), whatever the type, so a new type code needs no change here.
def record_result?(node: Ast.FunctionDecl) -> Bool
  case node.native
    some(native) -> native.codes.split("").any? do |code: String| code != code.downcase end
    none -> false
  end
end

# A type parameter of the enum stays as it is in a payload (`Full(T)`): it names no declaration.
def enum_sites(scan: Scan, node: Ast.EnumDecl) -> List[Site]
  out = defined(scan, named(node.name), node.name_span)
  for variant in node.variants
    out = out.concat(defined(scan, member("variant", node.name, variant.name), variant.name_span))
    for payload in variant.payload_types
      out = out.concat(type_sites(scan, payload, node.type_parameters))
    end
  end

  out
end

# The groups that the arguments of the attributes name, one site for each function of the group, the first function
# first: a position on the group selects it. The argument of `@Derive` has the linked name of its group; that of
# `@Derivation` is a group of the module with the prefix `declaring`. `span` is the group, the last part of `Orm.row`.
def attribute_sites(scan: Scan, attributes: List[Ast.Attribute], declaring: Optional[String]) -> List[Site]
  out: List[Site] = []
  for attribute in attributes
    for arg in attribute.args
      key = declaring.map { |prefix: String| prefix + arg.name }.unwrap_or(arg.linked)

      group = arg.name.split(".")[arg.name.split(".").size - 1]
      span = arg.span.with(start: after(arg.span.stop, -group.length))
      for function in scan.groups.get(key, [])
        out = out.concat(placed(scan, named(function), "attribute", span, arg.span))
      end
    end
  end

  out
end

def defined(scan: Scan, target: Target, span: Source.Span) -> List[Site]
  placed(scan, target, "definition", span, span)
end

def placed(scan: Scan, target: Target, kind: String, span: Source.Span, reach: Source.Span) -> List[Site]
  return [] if scan.wanted != "" and scan.wanted != target.key

  [Site(target: target, kind: kind, span: span, reach: reach, function: scan.function)]
end

# Every expression and statement below the roots.
def walk(scan: Scan, roots: List[Walk.Node]) -> List[Site]
  out: List[Site] = []
  work = roots
  at = 0
  while at < work.size
    node = work[at]
    at += 1
    case node
      Walk.Node.Expr(expr) -> out = out.concat(expression_sites(scan, expr))
      Walk.Node.Stmt(stmt) -> out = out.concat(statement_sites(scan, stmt))
    end

    work = work.concat(Walk.children(node))
  end

  out
end

def case_sites(scan: Scan, node: Ast.CaseStmt) -> List[Site]
  out: List[Site] = []
  for arm in node.arms
    out = out.concat(pattern_sites(scan, arm.pattern))
  end

  out
end

def statement_sites(scan: Scan, stmt: Ast.Stmt) -> List[Site]
  case stmt
    Ast.Stmt.Binding(node) -> optional_type_sites(scan, node.type, [])
    Ast.Stmt.Case(node) -> case_sites(scan, node)
    _ -> []
  end
end

def expression_sites(scan: Scan, expr: Ast.Expr) -> List[Site]
  case expr
    Ast.Expr.Call(node) -> name_sites(scan, node.name, node.span.start, "call")
    Ast.Expr.FunctionRef(node) -> name_sites(scan, node.name, after(node.span.start, 1), "value")
    Ast.Expr.ConstRef(node) -> placed(scan, named(node.name), "value", node.span, node.span)
    Ast.Expr.TypeName(node) ->
      if node.args.size > 0
        return type_sites(scan, Ast.TypeRef(id: node.id, name: node.name, args: node.args, span: node.span), [])
      end

      bounded_type_sites(scan, node.name, node.span.start, node.span.stop.offset, "type")
    Ast.Expr.EnumConstructor(node) -> enum_part_sites(scan, node.enum_name, node.variant_name, node.span, "construct")
    Ast.Expr.Construct(node) ->
      type_name_sites(scan, node.type_name, node.span.start, "construct").concat(
        field_sites(scan, node.type_name, node.args, "construct"),
      )
    Ast.Expr.Update(node) -> field_sites(scan, struct_of(scan, node.target), node.args, "construct")
    Ast.Expr.FieldAccess(node) ->
      return [] if glue?(node.span, node.name_span)

      access_sites(scan, node.id, node.target, node.name, node.name_span, node.safe.some?)
    Ast.Expr.MethodCall(node) ->
      return [] if glue?(node.span, node.name_span)

      if State.field_call?(scan.resolved, node.id)
        return field_read_sites(scan, node.target, node.name, node.name_span, node.safe.some?)
      end

      builtin_method_sites(scan, node.id, node.name_span)
    Ast.Expr.BlockLit(node) ->
      out: List[Site] = []
      for param in node.params
        out = out.concat(optional_type_sites(scan, param.type, []))
      end

      out
    Ast.Expr.Case(node) -> case_sites(scan, node)
    _ -> []
  end
end

# Whether a call or field access is made by the expansion of an `<<~EAG` template (syntax/eag.agc), which gives the
# whole node and its name one span, the tag or the line. A written call has its target before its name.
def glue?(span: Source.Span, name_span: Source.Span) -> Bool
  span.start.offset == name_span.start.offset and span.stop.offset == name_span.stop.offset
end

# `x.name`: a method that resolved to a builtin or a function of the program, else a field of the struct that the
# target is.
def access_sites(scan: Scan, id: Int, target: Ast.Expr, name: String, name_span: Source.Span, safe: Bool) -> List[Site]
  return builtin_method_sites(scan, id, name_span) if scan.resolved.has_key?(id)

  field_read_sites(scan, target, name, name_span, safe)
end

# The read of a struct field of the program, or the call of an Fn field (`x.name(args)`).
def field_read_sites(scan: Scan, target: Ast.Expr, name: String, name_span: Source.Span, safe: Bool) -> List[Site]
  owner = struct_of(scan, target)
  if safe
    owner = struct_inside(scan, target)
  end

  return [] if !known?(scan, owner)

  placed(scan, member("field", owner, name), "read", name_span, name_span)
end

def builtin_method_sites(scan: Scan, id: Int, name_span: Source.Span) -> List[Site]
  found = scan.resolved.get(id)
  return [] if found.none?

  case found.unwrap!
    State.Resolved.Call(name, _) ->
      # A derived method (`@Derive`) resolves to a function of the program, std/derive's.
      if CatalogJson.public(name).ok? or known?(scan, name)
        return placed(scan, named(name), "call", name_span, name_span)
      end

      []
    State.Resolved.TypeCall(name, _) -> placed(scan, named(name), "call", name_span, name_span)
    _ -> []
  end
end

# The linked name of the struct that the checker gave the expression as its type; "" when there is none.
def struct_of(scan: Scan, target: Ast.Expr) -> String
  id = Ast.expr_id(target)
  return T.name(scan.types[id]) if id < scan.types.size

  ""
end

# The linked name of the struct inside the Optional that the checker gave the expression as its type.
def struct_inside(scan: Scan, target: Ast.Expr) -> String
  id = Ast.expr_id(target)
  return T.name(T.item(scan.types[id])) if id < scan.types.size

  ""
end

# The name of a function (a call, a `&f`) or of a builtin, written from `start`.
def name_sites(scan: Scan, name: String, start: Source.Position, kind: String) -> List[Site]
  user = known?(scan, name)
  return [] if !user and !CatalogJson.public(name).ok?

  parts = written(scan.text, start)
  return [] if parts.size == 0

  whole = Source.Span(start: parts[0].start, stop: parts[parts.size - 1].stop)
  return placed(scan, named(name), kind, parts[parts.size - 1], whole) if user

  # A builtin is named with its namespace (`File.read`), which is part of the name.
  placed(scan, named(name), kind, whole, whole)
end

# Whether `name` is a declaration of the program or a builtin type that a std/ module re-exports (HttpWire.Request):
# both are written as a program declares them, so their sites are found alike.
def known?(scan: Scan, name: String) -> Bool = scan.declared.include?(name) or T.REEXPORTED_TYPES.has_key?(name)

# The name of a declared type written from `start`, or of a builtin one when the scan wants those.
def type_name_sites(scan: Scan, name: String, start: Source.Position, kind: String) -> List[Site]
  bounded_type_sites(scan, name, start, scan.text.length, kind)
end

# The same, reading only the names that end by offset `limit`: `Models.User.members` holds the type `Models.User`
# and then a method, which the text read from the start of the type would take for part of the type name.
def bounded_type_sites(scan: Scan, name: String, start: Source.Position, limit: Int, kind: String) -> List[Site]
  return [] if !known?(scan, name) and !(scan.builtin_types and RESERVED.include?(name))

  parts = written(scan.text, start).select do |part: Source.Span| part.stop.offset <= limit end
  return [] if parts.size == 0

  last = parts[parts.size - 1]
  placed(scan, named(name), kind, last, Source.Span(start: parts[0].start, stop: last.stop))
end

# `Shape.Circle` (or `Models.Shape.Circle`) written from the start of `span`: the enum is the part before the last, the
# variant the last. A position on the module alias or the enum selects the enum.
def enum_part_sites(scan: Scan, enum_name: String, variant_name: String, span: Source.Span, kind: String) -> List[Site]
  parts = written(scan.text, span.start)
  return [] if !known?(scan, enum_name) or parts.size < 2

  enum_part = parts[parts.size - 2]
  variant_part = parts[parts.size - 1]
  reach = Source.Span(start: parts[0].start, stop: enum_part.stop)
  placed(scan, named(enum_name), kind, enum_part, reach).concat(
    placed(scan, member("variant", enum_name, variant_name), kind, variant_part, variant_part),
  )
end

# The names of `name: value` pairs, which start at the name.
def field_sites(scan: Scan, owner: String, args: List[Ast.NamedArg], kind: String) -> List[Site]
  out: List[Site] = []
  return out if !known?(scan, owner)

  for arg in args
    span = Source.Span(start: arg.span.start, stop: after(arg.span.start, arg.name.length))
    out = out.concat(placed(scan, member("field", owner, arg.name), kind, span, span))
  end

  out
end

# The variants named by a pattern, nested patterns included.
def pattern_sites(scan: Scan, pattern: Ast.Pattern) -> List[Site]
  out: List[Site] = []
  work = [pattern]
  at = 0
  while at < work.size
    case work[at]
      Ast.Pattern.Variant(node) ->
        out = out.concat(enum_part_sites(scan, node.enum_name, node.variant_name, node.span, "pattern"))
        for slot in node.slots
          case slot
            Ast.Slot.Nested(inner) -> work = work.push(inner)
            _ -> work = work
          end
        end

      Ast.Pattern.Or(node) -> work = work.concat(node.patterns)
      _ -> work = work
    end

    at += 1
  end

  out
end

def optional_type_sites(scan: Scan, type: Optional[Ast.TypeRef], parameters: List[String]) -> List[Site]
  case type
    some(found) -> type_sites(scan, found, parameters)
    none -> []
  end
end

# The declared types named in an annotation, type arguments included. `parameters` are type parameters, which name no
# declaration even if the program declares a type of the same name.
def type_sites(scan: Scan, type: Ast.TypeRef, parameters: List[String]) -> List[Site]
  out: List[Site] = []
  work = [type]
  at = 0
  while at < work.size
    ref = work[at]
    at += 1
    written = ref.args.size > 0 or !parameters.any? do |parameter: String| parameter == ref.name end
    if written and !made?(ref)
      out = out.concat(type_name_sites(scan, ref.name, ref.span.start, "type"))
    end

    work = work.concat(ref.args)
  end

  out
end

# A type the parser made around a written one, with its span (the Result of an extern function that returns a
# resource): it is not written, so the name there is its argument's.
def made?(ref: Ast.TypeRef) -> Bool
  ref.args.any? do |arg: Ast.TypeRef| arg.span.start.offset == ref.span.start.offset end
end

# The position `count` characters further on the same line.
def after(start: Source.Position, count: Int) -> Source.Position
  Source.Position(offset: start.offset + count, line: start.line, column: start.column + count)
end

# The dotted name that the text holds from `start`, one span for each name between dots (`Models.User` has two). Only
# the first line of the name is read, which is where an alias, an enum and a variant are written.
def written(text: String, start: Source.Position) -> List[Source.Span]
  parts: List[Source.Span] = []
  first = start.offset
  from = 0
  at = 0
  while at <= HEAD_LIMIT and first + at < text.length
    character = text.at(first + at)
    if character == "."
      parts = piece(parts, start, from, at)
      from = at + 1
    elsif !NAME_CHARS.include?(character)
      break
    end

    at += 1
  end

  piece(parts, start, from, at)
end

# Adds the span from `from` to `to` (excluded), counted from `start`, when it holds a character.
def piece(parts: List[Source.Span], start: Source.Position, from: Int, to: Int) -> List[Source.Span]
  return parts if to <= from

  span = Source.Span(start: after(start, from), stop: after(start, to))
  parts.push(span)
end
