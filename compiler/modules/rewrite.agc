## The second half of the linker: rewrites the declarations of one file so that every name is the name of the linked
## program (resolve.agc), and so every file can share one program.
##
## Names are resolved in a fixed order (a node's own name first, then its parts in field order), so the first failure
## is always the same. Nodes keep their ids and spans. The recursion follows the depth of the tree: about
## one VM call per level (rewrite_expr passes to rewrite_compound with a tail call), so trees up to about 9,900 levels
## fit in the limit of 10,000 calls (the parser's nesting limit bounds the calls it makes, not the depth of the tree;
## see ast.agc).

import Builtins from "../catalog/builtins"
import {BARE_NAMES, ENTRIES, ENUMS} from "../catalog/builtins"
import NativeLibrary from "../packages/native_library"
import Ast from "../syntax/ast"
import Parser from "../syntax/parser"
import Source from "../syntax/source"
import Suggest from "../syntax/suggest"
import Declarations from "declarations"
import Failure from "link_failure"
import Modules from "modules"
import Resolve from "resolve"

## The module key of std/regex, whose compile a regex literal calls.
REGEX_MODULE = "std/regex.agc"

## The module key of std/eag, which a file with an `<<~EAG` template must import, as `require "eag"` does in Ruby.
EAG_MODULE = "std/eag.agc"

## The code of the error for a template without that import.
EAG_IMPORT_CODE = "CHECK-EAG-IMPORT"

## The names of a type that are written without parentheses (`User.members`) and read as a field access on the type.
TYPE_MEMBERS = ["members", "codec", "values"]

## The methods of a type that are called with parentheses (`Color.parse(text)`, `User.from_map(map)`).
TYPE_CALLS = ["parse", "from_map"]

## The declarations of a file in the linked program: its functions, structs, enums and aliases without the export,
## imports and module blocks left out (a module block is a module of its own, Modules.enter_block).
def rewrite_declarations(cx: Resolve.Context) -> Result[List[Ast.Decl]]
  out: List[Ast.Decl] = []
  for wrapped in cx.me.program.declarations
    kind = Declarations.kind_of(wrapped)
    if !Declarations.import?(kind) and !Declarations.module?(kind)
      out = out.push(try rewrite_decl(cx, Declarations.unwrap(wrapped)))
    end
  end

  ok(out)
end

private

def rewrite_decl(cx: Resolve.Context, decl: Ast.Decl) -> Result[Ast.Decl]
  case decl
    Ast.Decl.Function(node) -> rewrite_function(cx, node)
    Ast.Decl.Struct(node) -> rewrite_struct(cx, node)
    Ast.Decl.Enum(node) -> rewrite_enum(cx, node)
    Ast.Decl.TypeAlias(node) ->
      target = try rewrite_payload(cx, node.type_parameters, node.target)
      ok(Ast.Decl.TypeAlias(node.with(name: Resolve.identity(cx, node.name), target: target)))
    Ast.Decl.Resource(node) -> rewrite_resource(cx, node)
    Ast.Decl.Constant(node) -> rewrite_constant(cx, node)
    _ -> ok(decl)
  end
end

# A resource of a module block names its library as the block's functions do, so the checker and the VM find that the
# two belong to one module (an extern block's resource has no library: `module` is empty).
def rewrite_resource(cx: Resolve.Context, node: Ast.ResourceDecl) -> Result[Ast.Decl]
  module = node.module
  if module != ""
    module = try native_target(cx, module)
  end

  ok(Ast.Decl.Resource(node.with(name: Resolve.identity(cx, node.name), module: module)))
end

# The type parameters of a generic function stay as written in its signature and its body (annotations, block
# parameters, the target of JSON.decode), as those of a struct or an enum do in rewrite_payload.
def rewrite_function(outer: Resolve.Context, node: Ast.FunctionDecl) -> Result[Ast.Decl]
  cx = outer.with(type_parameters: node.type_parameters)
  params: List[Ast.Param] = []
  for param in node.params
    type = try rewrite_type(cx, param.type)
    default = try rewrite_optional_expr(cx, param.default)
    params = params.push(param.with(type: type, default: default))
  end

  result = try rewrite_type(cx, node.result)
  body = try rewrite_stmts(cx, node.body)
  native = try rewrite_native(cx, node.native)
  ok(
    Ast.Decl.Function(
      node.with(name: Resolve.identity(cx, node.name), params: params, result: result, body: body, native: native),
    ),
  )
end

# The library of an extern function of a package that its manifest declares ([native.NAME]) is the file or the system
# name it says for this system, or the PKG- failure when it says none; any other library stays as written.
def rewrite_native(cx: Resolve.Context, native: Optional[Ast.Native]) -> Result[Optional[Ast.Native]]
  case native
    some(found) -> ok(some(found.with(library: try native_target(cx, found.library))))
    none -> ok(native)
  end
end

# The library that `library` means in this file: the file or system name of this system when the manifest declares it,
# else the name as written.
def native_target(cx: Resolve.Context, library: String) -> Result[String]
  natives = cx.me.origin.natives
  return ok(library) if !natives.has_key?(library)

  target_text(cx, library, natives[library])
end

# A module with a `build` table is built here, when a file first uses it, so a program that never names it never
# starts the compiler; the Workspace keeps what it built for the rest of the run.
def target_text(cx: Resolve.Context, library: String, target: NativeLibrary.Target) -> Result[String]
  case target
    NativeLibrary.Target.File(path) -> ok(path)
    NativeLibrary.Target.System(name) -> ok(name)
    NativeLibrary.Target.Build(request) ->
      target_text(cx, library, NativeLibrary.build_target(cx.settings.workspace, request, library))
    NativeLibrary.Target.Unusable(failure) -> error(failure)
  end
end

# A constant keeps its place, takes its linked name and loses its export (the linked program has no exports).
def rewrite_constant(cx: Resolve.Context, node: Ast.ConstDecl) -> Result[Ast.Decl]
  type = try rewrite_optional_type(cx, node.type)
  value = try rewrite_expr(cx, node.value)
  ok(Ast.Decl.Constant(node.with(name: Resolve.identity(cx, node.name), type: type, value: value, exported: false)))
end

# A field type goes through rewrite_payload so that a type parameter of a generic struct keeps its name.
def rewrite_struct(cx: Resolve.Context, node: Ast.StructDecl) -> Result[Ast.Decl]
  fields: List[Ast.FieldDecl] = []
  for field in node.fields
    type = try rewrite_payload(cx, node.type_parameters, field.type)
    default = try rewrite_optional_expr(cx, field.default)
    fields = fields.push(field.with(type: type, default: default))
  end

  attributes = try rewrite_attributes(cx, node.attributes)
  ok(Ast.Decl.Struct(node.with(name: Resolve.identity(cx, node.name), fields: fields, attributes: attributes)))
end

# Each name of a `@Derive(...)` gets the linked name of its derivation: `Alias.group`, a public group of the module of
# the import alias; a bare name, a group that a function of this module declares with `@Derivation(name)`, else the
# one of std/derive, which the file imports in writing or through the attribute (Declarations.derive_import). The
# checker tells which bare names are derivations. Other attributes stay as written.
def rewrite_attributes(cx: Resolve.Context, attributes: List[Ast.Attribute]) -> Result[List[Ast.Attribute]]
  own = Declarations.derivation_groups(cx.me.program.declarations)
  out: List[Ast.Attribute] = []
  for attribute in attributes
    out = out.push(try derive_linked(cx, own, attribute))
  end

  ok(out)
end

def derive_linked(cx: Resolve.Context, own: Set[String], attribute: Ast.Attribute) -> Result[Ast.Attribute]
  return ok(attribute) if attribute.name != "Derive"

  module = cx.modules[Declarations.DERIVE_KEY]
  args: List[Ast.AttributeArg] = []
  for arg in attribute.args
    linked = Modules.linked_name(cx.modules, module, arg.name)
    if arg.name.include?(".")
      linked = try qualified_group(cx, arg)
    elsif own.include?(arg.name)
      linked = Resolve.identity(cx, arg.name)
    end

    args = args.push(arg.with(linked: linked))
  end

  ok(attribute.with(args: args))
end

# The linked name of the group of `@Derive(Alias.group)`: the alias is an import alias or a module block of the file
# (CHECK-UNKNOWN-NAME at it), not the one of std/derive, whose groups are written bare, and the group is a public one
# of that module (CHECK-UNKNOWN-DERIVATION, or CHECK-IMPORT-NAME for a private one, at the group).
def qualified_group(cx: Resolve.Context, arg: Ast.AttributeArg) -> Result[String]
  parts = arg.name.split(".")
  alias = parts[0]
  group = parts[1]
  key = cx.me.aliases.get(alias, "")
  if key == ""
    import_line = "import a module with import #{alias} from \"path\""
    help = Suggest.did_you_mean(alias, cx.me.aliases.keys).unwrap_or(import_line)
    return error(arg_failure(cx, part_span(arg.span, alias, true), "CHECK-UNKNOWN-NAME", "unknown module alias", help))
  end

  target = cx.modules[key]
  at = part_span(arg.span, group, false)
  if key == Declarations.DERIVE_KEY
    help = "write @Derive(#{group})"
    message = "a derivation of std/derive takes no alias"
    return error(arg_failure(cx, at, "CHECK-UNKNOWN-DERIVATION", message, help))
  end

  public = Declarations.public_derivation_groups(target.program.declarations)
  return ok(target.prefix + group) if public.include?(group)

  if Declarations.derivation_groups(target.program.declarations).include?(group)
    place = "\"#{target.name}\""
    if target.block != ""
      place = "module #{target.block} of #{place}"
    end

    help = "the functions of #{group} are private in #{place}"
    if !target.origin.library and target.origin.package == ""
      help += ": move them above private there"
    end

    return error(arg_failure(cx, at, "CHECK-IMPORT-NAME", "the derivation #{group} is private", help))
  end

  known = public.to_a.sort.map do |name: String| "#{alias}.#{name}" end
  listed = "#{alias} declares no derivation"
  if !known.empty?
    listed = "the derivations of #{alias} are #{known.join(", ")}"
  end

  help = Suggest.did_you_mean(arg.name, known).unwrap_or(listed)
  error(arg_failure(cx, at, "CHECK-UNKNOWN-DERIVATION", "unknown derivation \"#{arg.name}\"", help))
end

def arg_failure(cx: Resolve.Context, span: Source.Span, code: String, message: String, help: String) -> String
  Failure.fail_at(Failure.Site(file: cx.me.file, span: span), code, message, Failure.hint(help))
end

# The span of the alias (`first`) or of the group in the span of `Alias.group`: each is one token at an end of it.
def part_span(span: Source.Span, part: String, first: Bool) -> Source.Span
  size = part.length
  if first
    stop = span.start.with(offset: span.start.offset + size, column: span.start.column + size)
    return span.with(stop: stop)
  end

  span.with(start: span.stop.with(offset: span.stop.offset - size, column: span.stop.column - size))
end

def rewrite_enum(cx: Resolve.Context, node: Ast.EnumDecl) -> Result[Ast.Decl]
  variants: List[Ast.EnumVariant] = []
  for variant in node.variants
    payload: List[Ast.TypeRef] = []
    for type in variant.payload_types
      payload = payload.push(try rewrite_payload(cx, node.type_parameters, type))
    end

    variants = variants.push(variant.with(payload_types: payload))
  end

  ok(Ast.Decl.Enum(node.with(name: Resolve.identity(cx, node.name), variants: variants)))
end

# A type that is a type parameter of the struct, enum or generic alias (T) stays as it is, in a field, a payload or an
# alias target.
def rewrite_payload(cx: Resolve.Context, parameters: List[String], type: Ast.TypeRef) -> Result[Ast.TypeRef]
  name = type.name
  if type.args.size > 0 or !parameters.any? do |parameter| parameter == type.name end
    name = try Resolve.resolve_type(cx, type.name, type.args.size, type.span)
  end

  args: List[Ast.TypeRef] = []
  for arg in type.args
    args = args.push(try rewrite_payload(cx, parameters, arg))
  end

  ok(type.with(name: name, args: args))
end

def rewrite_type(cx: Resolve.Context, type: Ast.TypeRef) -> Result[Ast.TypeRef]
  name = type.name
  if type.args.size > 0 or !cx.type_parameters.any? do |parameter| parameter == type.name end
    name = try Resolve.resolve_type(cx, type.name, type.args.size, type.span)
  end

  args: List[Ast.TypeRef] = []
  for arg in type.args
    args = args.push(try rewrite_type(cx, arg))
  end

  ok(type.with(name: name, args: args))
end

def rewrite_optional_type(cx: Resolve.Context, type: Optional[Ast.TypeRef]) -> Result[Optional[Ast.TypeRef]]
  case type
    some(found) -> ok(some(try rewrite_type(cx, found)))
    none -> ok(type)
  end
end

def rewrite_stmts(cx: Resolve.Context, stmts: List[Ast.Stmt]) -> Result[List[Ast.Stmt]]
  out: List[Ast.Stmt] = []
  for stmt in stmts
    out = out.push(try rewrite_stmt(cx, stmt))
  end

  ok(out)
end

def rewrite_stmt(cx: Resolve.Context, stmt: Ast.Stmt) -> Result[Ast.Stmt]
  case stmt
    Ast.Stmt.Binding(node) ->
      type = try rewrite_optional_type(cx, node.type)
      value = try rewrite_expr(cx, node.value)
      ok(Ast.Stmt.Binding(node.with(type: type, value: value)))
    Ast.Stmt.Return(node) ->
      value = try rewrite_optional_expr(cx, node.value)
      ok(Ast.Stmt.Return(node.with(value: value)))
    Ast.Stmt.Expression(node) -> ok(Ast.Stmt.Expression(node.with(value: try rewrite_expr(cx, node.value))))
    Ast.Stmt.If(node) -> rewrite_if(cx, node)
    Ast.Stmt.While(node) ->
      condition = try rewrite_expr(cx, node.condition)
      body = try rewrite_stmts(cx, node.body)
      ok(Ast.Stmt.While(node.with(condition: condition, body: body)))
    Ast.Stmt.For(node) ->
      found = parameter_members(cx, node)
      iterable = found.unwrap_or(node.iterable)
      if found.none?
        iterable = try rewrite_expr(cx, node.iterable)
      end

      body = try rewrite_stmts(cx, node.body)
      ok(Ast.Stmt.For(node.with(iterable: iterable, body: body)))
    Ast.Stmt.Control(_) -> ok(stmt)
    Ast.Stmt.Case(node) -> ok(Ast.Stmt.Case(try rewrite_case(cx, node)))
  end
end

def rewrite_if(cx: Resolve.Context, node: Ast.IfStmt) -> Result[Ast.Stmt]
  branches: List[Ast.IfBranch] = []
  for branch in node.branches
    condition = try rewrite_expr(cx, branch.condition)
    body = try rewrite_stmts(cx, branch.body)
    branches = branches.push(branch.with(condition: condition, body: body))
  end

  else_body = node.else_body
  case node.else_body
    some(body) -> else_body = some(try rewrite_stmts(cx, body))
    none -> else_body = node.else_body
  end

  ok(Ast.Stmt.If(node.with(branches: branches, else_body: else_body)))
end

def rewrite_case(cx: Resolve.Context, node: Ast.CaseStmt) -> Result[Ast.CaseStmt]
  value = try rewrite_expr(cx, node.value)
  arms: List[Ast.CaseArm] = []
  for arm in node.arms
    pattern = try rewrite_pattern(cx, arm.pattern)
    guard = try rewrite_optional_expr(cx, arm.guard)
    body = try rewrite_stmts(cx, arm.body)
    arms = arms.push(arm.with(pattern: pattern, guard: guard, body: body))
  end

  ok(node.with(value: value, arms: arms))
end

# A variant pattern names its enum, and so does each variant nested in its slots.
def rewrite_pattern(cx: Resolve.Context, pattern: Ast.Pattern) -> Result[Ast.Pattern]
  case pattern
    Ast.Pattern.Variant(node) ->
      name = try Resolve.resolve(cx, node.enum_name, Resolve.Want.Enum, node.span, false)
      slots: List[Ast.Slot] = []
      for slot in node.slots
        case slot
          Ast.Slot.Nested(inner) -> slots = slots.push(Ast.Slot.Nested(try rewrite_pattern(cx, inner)))
          _ -> slots = slots.push(slot)
        end
      end

      ok(Ast.Pattern.Variant(node.with(enum_name: name, slots: slots)))
    Ast.Pattern.Or(node) ->
      patterns: List[Ast.Pattern] = []
      for inner in node.patterns
        patterns = patterns.push(try rewrite_pattern(cx, inner))
      end

      ok(Ast.Pattern.Or(node.with(patterns: patterns)))
    _ -> ok(pattern)
  end
end

def rewrite_optional_expr(cx: Resolve.Context, expr: Optional[Ast.Expr]) -> Result[Optional[Ast.Expr]]
  case expr
    some(found) -> ok(some(try rewrite_expr(cx, found)))
    none -> ok(expr)
  end
end

def rewrite_exprs(cx: Resolve.Context, exprs: List[Ast.Expr]) -> Result[List[Ast.Expr]]
  out: List[Ast.Expr] = []
  for expr in exprs
    out = out.push(try rewrite_expr(cx, expr))
  end

  ok(out)
end

def rewrite_named(cx: Resolve.Context, args: List[Ast.NamedArg]) -> Result[List[Ast.NamedArg]]
  out: List[Ast.NamedArg] = []
  for arg in args
    out = out.push(arg.with(value: try rewrite_expr(cx, arg.value)))
  end

  ok(out)
end

def rewrite_expr(cx: Resolve.Context, expr: Ast.Expr) -> Result[Ast.Expr]
  case expr
    Ast.Expr.Literal(_) -> ok(expr)
    Ast.Expr.Name(_) -> ok(expr)
    Ast.Expr.TypeName(node) -> rewrite_type_name(cx, node)
    Ast.Expr.Call(node) -> rewrite_call(cx, node)
    Ast.Expr.EnumConstructor(node) ->
      parts = node.enum_name.split(".")
      if node.args.size == 0 and parts.size == 2 and Resolve.aliased_block(cx, parts[0], parts[1]) != ""
        # Alias.Block.NAME or Alias.Block.Type, which the parser reads as a variant.
        written = "#{node.enum_name}.#{node.variant_name}"
        return rewrite_type_name(cx, Ast.TypeName(id: node.id, name: written, args: [], span: node.span))
      end

      name = try Resolve.resolve(cx, node.enum_name, Resolve.Want.Enum, node.span, false)
      args = try rewrite_exprs(cx, node.args)
      ok(Ast.Expr.EnumConstructor(node.with(enum_name: name, args: args)))
    Ast.Expr.FunctionRef(node) ->
      name = try Resolve.resolve(cx, node.name, Resolve.Want.Function, node.span, false)
      ok(Ast.Expr.FunctionRef(node.with(name: name)))
    Ast.Expr.Construct(node) -> rewrite_construct(cx, node)
    Ast.Expr.RegexLit(node) -> ok(Ast.Expr.RegexLit(rewrite_regex(cx, node)))
    Ast.Expr.EagLit(node) -> rewrite_eag(cx, node)
    Ast.Expr.Case(node) -> ok(Ast.Expr.Case(try rewrite_case(cx, node)))
    _ -> rewrite_compound(cx, expr)
  end
end

# A template needs `import ... from "std/eag"` in any form (CHECK-EAG-IMPORT); its code is rewritten as any code.
def rewrite_eag(cx: Resolve.Context, node: Ast.EagLit) -> Result[Ast.Expr]
  if !cx.me.imports.any? do |key: String| key == EAG_MODULE end
    site = Failure.Site(file: cx.me.file, span: node.span)
    help = "add import EAG from \"std/eag\"; any import of std/eag will do"
    return error(Failure.fail_at(site, EAG_IMPORT_CODE, "an EAG template needs std/eag", Failure.hint(help)))
  end

  call = try rewrite_expr(cx, node.call)
  ok(Ast.Expr.EagLit(node.with(call: call)))
end

# The call inside a regex literal names std/regex's compile when the file imports std/regex in any form; it stays ""
# otherwise, which the checker reports as CHECK-REGEX-IMPORT. The rest of the call needs no rewrite.
def rewrite_regex(cx: Resolve.Context, node: Ast.RegexLit) -> Ast.RegexLit
  return node if !cx.me.imports.any? do |key: String| key == REGEX_MODULE end

  name = Modules.linked_name(cx.modules, cx.modules[REGEX_MODULE], "compile")
  case node.call
    Ast.Expr.MethodCall(unwrap) ->
      case unwrap.target
        Ast.Expr.Call(call) ->
          target = Ast.Expr.Call(call.with(name: name))
          node.with(call: Ast.Expr.MethodCall(unwrap.with(target: target)))
        _ -> node
      end

    _ -> node
  end
end

# x |> A.B.c() whose head A is no builtin family: the parser makes it the piped call A.B.c without knowing the
# families (Parser.pipe_insert), so the linker gives the parser's PARSE-PIPE-TARGET.
def bad_pipe_target?(cx: Resolve.Context, node: Ast.Call) -> Bool
  parts = node.name.split(".")
  node.piped and parts.size == 3 and !Resolve.family?(cx, parts[0])
end

# PARSE-PIPE-TARGET at the right side of |>, as the parser reports it.
def pipe_target_failure(cx: Resolve.Context, span: Source.Span) -> String
  site = Failure.Site(file: cx.me.file, span: span)
  help = Failure.hint(Parser.PIPE_TARGET_HINT)
  Failure.fail_at(site, Parser.PIPE_TARGET_CODE, Parser.PIPE_TARGET_MESSAGE, help)
end

# x |> try A.B.c() of no family is reported with its try, as the parser reports x |> try f; a try before the whole
# pipe starts before x and is not part of the right side.
def rewrite_try(cx: Resolve.Context, node: Ast.TryExpr) -> Result[Ast.Expr]
  return error(pipe_target_failure(cx, node.span)) if bad_piped_try?(cx, node)

  ok(Ast.Expr.Try(node.with(operand: try rewrite_expr(cx, node.operand))))
end

def bad_piped_try?(cx: Resolve.Context, node: Ast.TryExpr) -> Bool
  case node.operand
    Ast.Expr.Call(call) ->
      bad_pipe_target?(cx, call) and node.span.start.offset > Ast.expr_span(call.args[0]).stop.offset
    _ -> false
  end
end

def rewrite_call(cx: Resolve.Context, node: Ast.Call) -> Result[Ast.Expr]
  parts = node.name.split(".")
  return error(pipe_target_failure(cx, node.span)) if bad_pipe_target?(cx, node)

  if parts.size == 2 and Resolve.constant_identity(cx, parts[0]) != ""
    return rewrite_constant_member(cx, node, Resolve.constant_identity(cx, parts[0]), parts[0].length, parts[1])
  end

  return pipe_method(cx, node) if pipe_method?(cx, node, parts)

  plain = node.args.size == 0 and !node.parenthesized and !node.piped
  type_member = parts.size == 2 and TYPE_MEMBERS.include?(parts[1])
  if type_member and plain and Resolve.declared_type?(cx, parts[0])
    return rewrite_members(cx, node, parts[0], parts[1])
  end

  if plain and parts.size == 2 and parts[1] == "codec" and cx.type_parameters.include?(parts[0])
    return ok(parameter_access(cx, node, parts[0], "codec"))
  end

  if parts.size == 2 and parts[1] == "build" and build_block?(node)
    known = Resolve.declared_type?(cx, parts[0])
    return rewrite_build(cx, node, parts[0], known) if known or cx.type_parameters.include?(parts[0])
  end

  if parts.size == 2 and TYPE_CALLS.include?(parts[1]) and node.parenthesized and !node.piped
    return rewrite_type_call(cx, node, parts[0], parts[1]) if Resolve.declared_type?(cx, parts[0])
  end

  if parts.size == 2 and !node.piped and struct_member?(cx, parts[0], parts[1])
    return rewrite_type_call(cx, node, parts[0], parts[1]) if node.parenthesized
    return rewrite_members(cx, node, parts[0], parts[1]) if plain
  end

  name = try Resolve.resolve(cx, node.name, Resolve.Want.Function, node.span, false)
  args = try rewrite_exprs(cx, node.args)
  entry = false
  if name == "Native.load" and args.size == 1
    entry = declared_native?(cx, args[0])
    args = [try native_load_library(cx, args[0], name)]
  end

  if name == "Native.function?" and args.size == 2
    args = [try native_load_library(cx, args[0], name), args[1]]
  end

  named = try rewrite_named(cx, node.named)
  ok(Ast.Expr.Call(node.with(name: name, args: args, named: named, entry: entry)))
end

# `x |> name(a)` with a bare name that is no function of this file, no function it imports by name and no builtin
# function is the method call x.name(a): `xs |> map(f)` is `xs.map(f)` and `xs |> sum()` is `xs.sum`. A function of
# the program with the same name wins, so a program that pipes into its own `map` keeps its meaning. The checker judges
# the method; a name that is no method of the receiver either is CHECK-UNKNOWN-NAME, as for an unknown function.
def pipe_method?(cx: Resolve.Context, node: Ast.Call, parts: List[String]) -> Bool
  return false if !node.piped or parts.size != 1 or node.args.size == 0

  name = parts[0]
  !cx.me.names.has_key?(name) and !cx.me.named.has_key?(name) and !BARE_NAMES.include?(name)
end

# The method call of a piped call (pipe_method?): the first argument is the receiver, the others are the arguments. It
# keeps the id and the span of the call written right of `|>`, which starts at the name.
def pipe_method(cx: Resolve.Context, node: Ast.Call) -> Result[Ast.Expr]
  target = try rewrite_expr(cx, node.args[0])
  args = try rewrite_exprs(cx, node.args.drop(1))
  named = try rewrite_named(cx, node.named)
  start = node.span.start
  size = node.name.length
  stop = Source.Position(offset: start.offset + size, line: start.line, column: start.column + size)
  name_span = Source.Span(start: start, stop: stop)
  ok(
    Ast.Expr.MethodCall(
      Ast.MethodCall(
        id: node.id,
        target: target,
        name: node.name,
        name_span: name_span,
        args: args,
        span: node.span,
        named: named,
      ),
    ),
  )
end

# `Family.Member&.fn` and `Alias.Block&.fn`: the receiver is a group of functions, not an Optional.
def safe_family_failure(cx: Resolve.Context, dot: Source.Span) -> String
  site = Failure.Site(file: cx.me.file, span: dot)
  message = "&. needs an Optional, and this receiver is a module"
  Failure.fail_at(site, "CHECK-SAFE-NAV-RECEIVER", message, Failure.hint("write . for a module function"))
end

# The type name written at the start of `node`, as the receiver of a member: the linked name, with an id past the
# ids of
# the program.
def type_receiver(cx: Resolve.Context, node: Ast.Call, written: String) -> Result[Ast.Expr]
  linked = try Resolve.resolve(cx, written, Resolve.Want.Type, node.span, false)
  start = node.span.start
  size = written.length
  stop = Source.Position(offset: start.offset + size, line: start.line, column: start.column + size)
  ok(
    Ast.Expr.TypeName(
      Ast.TypeName(id: cx.ids + node.id, name: linked, args: [], span: Source.Span(start: start, stop: stop)),
    ),
  )
end

# Type.members, Type.codec and Type.values, written without parentheses and not piped, on a type of this file or one
# it imports by name is a field access on the type name, as for a type behind an alias (`Alias.Type.members`), which
# has no parenthesized form either; so is any other member of a struct (`User.row_schema`, a derivation of the type).
# The checker decides whether the type is a struct (or, for codec, can be decoded; for values, an enum). The type name
# takes an id past the ids of the program, like the receiver of a constant.
def rewrite_members(cx: Resolve.Context, node: Ast.Call, written: String, member: String) -> Result[Ast.Expr]
  receiver = try type_receiver(cx, node, written)
  name_span = member_span(cx, node, written.length, member)
  ok(
    Ast.Expr.FieldAccess(
      Ast.FieldAccess(id: node.id, target: receiver, name: member, name_span: name_span, span: node.span),
    ),
  )
end

# The head `T.members` of a `comptime for`, T a type parameter of the function: a field access on the type name T, as
# for a declared type, which the checker binds in each instance of the template (check/comptime_templates.agc).
def parameter_members(cx: Resolve.Context, node: Ast.ForStmt) -> Optional[Ast.Expr]
  return none if !node.compile_time

  case node.iterable
    Ast.Expr.Call(call) ->
      parts = call.name.split(".")
      plain = call.args.size == 0 and !call.parenthesized and !call.piped
      return none if !plain or parts.size != 2 or parts[1] != "members"
      return none if !cx.type_parameters.include?(parts[0])

      some(parameter_access(cx, call, parts[0], "members"))
    _ -> none
  end
end

# `T.members` or `T.codec` on the type parameter T: a field access on the type name T, as for a declared type, which
# the checker binds in each instance of the template (check/comptime_templates.agc).
def parameter_access(cx: Resolve.Context, call: Ast.Call, name: String, member: String) -> Ast.Expr
  name_span = member_span(cx, call, name.length, member)
  target = parameter_receiver(cx, call, name)
  access = Ast.FieldAccess(id: call.id, target: target, name: member, name_span: name_span, span: call.span)
  Ast.Expr.FieldAccess(access)
end

# The type parameter `name` written at the start of the call, as a type name with an id past the ids of the program.
def parameter_receiver(cx: Resolve.Context, call: Ast.Call, name: String) -> Ast.Expr
  start = call.span.start
  size = name.length
  stop = Source.Position(offset: start.offset + size, line: start.line, column: start.column + size)
  Ast.Expr.TypeName(
    Ast.TypeName(id: cx.ids + call.id, name: name, args: [], span: Source.Span(start: start, stop: stop)),
  )
end

# `Type.build do |field| ... end`: one block (not a lambda), not piped.
def build_block?(node: Ast.Call) -> Bool
  return false if node.args.size != 1 or node.piped or node.parenthesized

  case node.args[0]
    Ast.Expr.BlockLit(block) -> !block.lambda
    _ -> false
  end
end

# `Type.build do |field| ... end` on a declared type or a type parameter is a method call on the type name, which the
# checker copies once per field (check_stmt.agc).
def rewrite_build(cx: Resolve.Context, node: Ast.Call, written: String, declared: Bool) -> Result[Ast.Expr]
  receiver = parameter_receiver(cx, node, written)
  if declared
    receiver = try type_receiver(cx, node, written)
  end

  args = try rewrite_exprs(cx, node.args)
  name_span = member_span(cx, node, written.length, "build")
  ok(
    Ast.Expr.MethodCall(
      Ast.MethodCall(id: node.id, target: receiver, name: "build", name_span: name_span, args: args, span: node.span),
    ),
  )
end

# A member of a struct's name other than its builtins (Type.members, Type.build ...): a derivation of the type may give
# it. A builtin function of the same name wins (`Ref.new` beside a program's own `struct Ref`).
def struct_member?(cx: Resolve.Context, type: String, member: String) -> Bool
  return false if TYPE_MEMBERS.include?(member) or member == "build" or ENTRIES.has_key?("#{type}.#{member}")

  Resolve.declared_struct?(cx, type)
end

# Type.parse(text) and Type.from_map(map), not piped, on a type of this file or one it imports by name are a method
# call on the type name, as `Alias.Type.parse(text)` is, and so is any other call on a struct (`User.from_row(row)`).
# The checker decides whether the type is an enum that has values, or a struct that derives the method.
def rewrite_type_call(cx: Resolve.Context, node: Ast.Call, written: String, method: String) -> Result[Ast.Expr]
  receiver = try type_receiver(cx, node, written)
  args = try rewrite_exprs(cx, node.args)
  named = try rewrite_named(cx, node.named)
  ok(
    Ast.Expr.MethodCall(
      Ast.MethodCall(
        id: node.id,
        target: receiver,
        name: method,
        name_span: member_span(cx, node, written.length, method),
        args: args,
        span: node.span,
        named: named,
      ),
    ),
  )
end

# The library of Native.load and Native.function? (CALLER) is a string literal that means what it means in
# `extern "NAME"`: a name or an absolute path, which the manifest's [native.NAME] turns into the file or the system
# name of this system (rewrite_native). Anything else is CHECK-NATIVE-LOAD at the argument. A call with another number
# of arguments is left to the checker.
def native_load_library(cx: Resolve.Context, arg: Ast.Expr, caller: String) -> Result[Ast.Expr]
  case arg
    Ast.Expr.Literal(node) ->
      case node.value
        Ast.LitValue.Text(library) ->
          if !Parser.library_name?(library)
            message = "\"#{library}\" is not a library name or an absolute path"
            return error(native_load_failure(cx, arg, message, Parser.EXTERN_LIBRARY_HELP))
          end

          ok(Ast.Expr.Literal(node.with(value: Ast.LitValue.Text(try native_target(cx, library)))))
        _ -> error(literal_required(cx, arg, caller))
      end

    _ -> error(literal_required(cx, arg, caller))
  end
end

# Whether the library of Native.load is the name of a `[native]` entry of the file's manifest.
def declared_native?(cx: Resolve.Context, arg: Ast.Expr) -> Bool
  case arg
    Ast.Expr.Literal(node) ->
      case node.value
        Ast.LitValue.Text(library) -> cx.me.origin.natives.has_key?(library)
        _ -> false
      end

    _ -> false
  end
end

def literal_required(cx: Resolve.Context, arg: Ast.Expr, caller: String) -> String
  help = "write the library as a \"...\" string, such as \"libm.so.6\""
  native_load_failure(cx, arg, "the library of #{caller} is a string literal", help)
end

def native_load_failure(cx: Resolve.Context, arg: Ast.Expr, message: String, help: String) -> String
  site = Failure.Site(file: cx.me.file, span: Ast.expr_span(arg))
  Failure.fail_at(site, "CHECK-NATIVE-LOAD", message, Failure.hint(help))
end

# NAME.x on a constant: a field access when written with no parentheses and no arguments (a block is an argument), a
# method call otherwise (docs/grammar/06-semantics.md). The receiver is the name alone, with an id past the
# ids of the program, since the call has only one.
def rewrite_constant_member(
  cx: Resolve.Context,
  node: Ast.Call,
  linked: String,
  length: Int,
  member: String,
) -> Result[Ast.Expr]
  start = node.span.start
  stop = Source.Position(offset: start.offset + length, line: start.line, column: start.column + length)
  receiver = Ast.Expr.ConstRef(
    Ast.ConstRef(id: cx.ids + node.id, name: linked, span: Source.Span(start: start, stop: stop)),
  )

  name_span = member_span(cx, node, length, member)
  if node.args.size == 0 and !node.parenthesized
    return ok(
      Ast.Expr.FieldAccess(
        Ast.FieldAccess(id: node.id, target: receiver, name: member, name_span: name_span, span: node.span),
      ),
    )
  end

  args = try rewrite_exprs(cx, node.args)
  named = try rewrite_named(cx, node.named)
  ok(
    Ast.Expr.MethodCall(
      Ast.MethodCall(
        id: node.id,
        target: receiver,
        name: member,
        name_span: name_span,
        args: args,
        span: node.span,
        named: named,
      ),
    ),
  )
end

# The span of the member in `NAME.member`: the parser made one name of the call, so the member is found in the text
# after NAME. Only blanks and the dot lie between them, so the first occurrence is the member; a line break may stand
# before the dot (`NAME\n  .member`), so the line and the column come from the text, not from the start of the call.
# The span of the call stands in if the text does not hold the member.
def member_span(cx: Resolve.Context, node: Ast.Call, length: Int, member: String) -> Source.Span
  start = node.span.start
  after = start.offset + length
  size = node.span.stop.offset - after
  return node.span if size <= 0 or after + size > cx.me.text.length

  found = cx.me.text.slice(after, size).index_of(member)
  return node.span if found.none?

  first = member_position(cx.me.text, after, found.unwrap!, start.line, start.column + length)
  last = Source.Position(offset: first.offset + member.length, line: first.line, column: first.column + member.length)
  Source.Span(start: first, stop: last)
end

# The position `gap` characters after `from`, where `from` is at `line` and `column`: each line break in between moves
# the line on and puts the column back to 1 after the break.
def member_position(text: String, from: Int, gap: Int, line: Int, column: Int) -> Source.Position
  at = from
  row = line
  col = column
  while at < from + gap
    if text.at(at) == "\n"
      row += 1
      col = 1
    else
      col += 1
    end

    at += 1
  end

  Source.Position(offset: from + gap, line: row, column: col)
end

# The expressions that only rewrite their parts, in the order of their fields.
def rewrite_compound(cx: Resolve.Context, expr: Ast.Expr) -> Result[Ast.Expr]
  case expr
    Ast.Expr.Invoke(node) ->
      target = try rewrite_expr(cx, node.target)
      args = try rewrite_exprs(cx, node.args)
      ok(Ast.Expr.Invoke(node.with(target: target, args: args)))
    Ast.Expr.Update(node) ->
      target = try rewrite_expr(cx, node.target)
      args = try rewrite_named(cx, node.args)
      ok(Ast.Expr.Update(node.with(target: target, args: args, visible: some(cx.visible))))
    Ast.Expr.ListLit(node) -> ok(Ast.Expr.ListLit(node.with(elements: try rewrite_exprs(cx, node.elements))))
    Ast.Expr.MapLit(node) -> rewrite_map(cx, node)
    Ast.Expr.FieldAccess(node) ->
      if node.safe.some? and family_member(cx, node.target, node.name) != ""
        return error(safe_family_failure(cx, node.safe.unwrap!))
      end

      if family_member(cx, node.target, node.name) != ""
        return member_call(cx, node.target, node.id, node.name, [], [], false, node.span)
      end

      ok(Ast.Expr.FieldAccess(node.with(target: try rewrite_expr(cx, node.target))))
    Ast.Expr.MethodCall(node) ->
      if node.safe.some? and family_member(cx, node.target, node.name) != ""
        return error(safe_family_failure(cx, node.safe.unwrap!))
      end

      if family_member(cx, node.target, node.name) != ""
        return member_call(cx, node.target, node.id, node.name, node.args, node.named, true, node.span)
      end

      target = try rewrite_expr(cx, node.target)
      args = try rewrite_exprs(cx, node.args)
      named = try rewrite_named(cx, node.named)
      ok(Ast.Expr.MethodCall(node.with(target: target, args: args, named: named)))
    Ast.Expr.Interpolation(node) -> rewrite_interpolation(cx, node)
    Ast.Expr.BlockLit(node) -> rewrite_block(cx, node)
    Ast.Expr.Index(node) ->
      target = try rewrite_expr(cx, node.target)
      index = try rewrite_expr(cx, node.index)
      ok(Ast.Expr.Index(node.with(target: target, index: index)))
    Ast.Expr.Try(node) -> rewrite_try(cx, node)
    Ast.Expr.Unary(node) -> ok(Ast.Expr.Unary(node.with(operand: try rewrite_expr(cx, node.operand))))
    Ast.Expr.Binary(node) ->
      left = try rewrite_expr(cx, node.left)
      right = try rewrite_expr(cx, node.right)
      ok(Ast.Expr.Binary(node.with(left: left, right: right)))
    _ -> ok(expr)
  end
end

# The name Family.Member when the target is a member of a builtin family that is no type (OpenSSL.Digest), or "": the
# parser reads Family.Member.fn(args) as a method call on that name, which is the call of the builtin
# Family.Member.fn. A name that is no member of the family counts too, so the call reports it
# (Resolve.member_function). So does a type of the family before any method but codec and members (File.Info.size):
# the unknown function File.Info.size, as for any other Type.fn. An enum of the family with no payloads also keeps
# values and parse (System.Signal.values), which the checker reads.
def family_member(cx: Resolve.Context, target: Ast.Expr, method: String) -> String
  case target
    Ast.Expr.TypeName(node) ->
      parts = node.name.split(".")
      if parts.size == 2 and Resolve.family?(cx, parts[0]) and called_member?(parts[0], parts[1], method)
        return node.name
      elsif parts.size == 2 and Resolve.aliased_block(cx, parts[0], parts[1]) != ""
        # Alias.Block.fn(args): a function of a module block that the module under the alias exports.
        return node.name
      end

      ""
    _ -> ""
  end
end

# True when Family.Member.method is the call of a builtin function: Member is a group of functions, or a type before
# any method but codec, members, and values and parse of an enum with no payloads.
def called_member?(family: String, member: String, method: String) -> Bool
  return true if !Builtins.member_type?(family, member)
  return false if method == "codec" or method == "members"

  !((method == "values" or method == "parse") and Builtins.plain_enum?("#{family}.#{member}"))
end

# Family.Member.fn(args), or Family.Member.fn with no parentheses: the call of the builtin Family.Member.fn, with the
# id and span of the method call or field access it was read as. A member the family lacks is reported at the written
# Family.Member.
def member_call(
  cx: Resolve.Context,
  target: Ast.Expr,
  id: Int,
  method: String,
  args: List[Ast.Expr],
  named: List[Ast.NamedArg],
  parenthesized: Bool,
  span: Source.Span,
) -> Result[Ast.Expr]
  name = "#{family_member(cx, target, method)}.#{method}"
  try Resolve.resolve(cx, name, Resolve.Want.Function, Ast.expr_span(target), false)
  call = Ast.Call(id: id, name: name, args: args, piped: false, parenthesized: parenthesized, span: span, named: named)
  rewrite_call(cx, call)
end

def rewrite_map(cx: Resolve.Context, node: Ast.MapLit) -> Result[Ast.Expr]
  entries: List[Ast.MapEntry] = []
  for entry in node.entries
    key = try rewrite_expr(cx, entry.key)
    value = try rewrite_expr(cx, entry.value)
    entries = entries.push(entry.with(key: key, value: value))
  end

  ok(Ast.Expr.MapLit(node.with(entries: entries)))
end

def rewrite_interpolation(cx: Resolve.Context, node: Ast.Interpolation) -> Result[Ast.Expr]
  parts: List[Ast.Part] = []
  for part in node.parts
    case part
      Ast.Part.Text(_) -> parts = parts.push(part)
      Ast.Part.Code(code) -> parts = parts.push(Ast.Part.Code(try rewrite_expr(cx, code)))
    end
  end

  ok(Ast.Expr.Interpolation(node.with(parts: parts)))
end

def rewrite_block(cx: Resolve.Context, node: Ast.BlockLit) -> Result[Ast.Expr]
  params: List[Ast.BlockParam] = []
  for param in node.params
    params = params.push(param.with(type: try rewrite_optional_type(cx, param.type)))
  end

  body = try rewrite_stmts(cx, node.body)
  ok(Ast.Expr.BlockLit(node.with(params: params, body: body)))
end

# Enum.Variant, written without parentheses, is a variant of an enum of this file, one imported by name or a builtin
# one; a name that is a constant of this file, imported by name or exported by an alias (Alias.NAME) is a read of it;
# any other name is a type.
def rewrite_type_name(cx: Resolve.Context, node: Ast.TypeName) -> Result[Ast.Expr]
  if node.args.size > 0
    type = try rewrite_type(cx, Ast.TypeRef(id: node.id, name: node.name, args: node.args, span: node.span))
    return ok(Ast.Expr.TypeName(node.with(name: type.name, args: type.args)))
  end

  parts = node.name.split(".")
  if parts.size == 1 and cx.type_parameters.any? do |parameter| parameter == node.name end
    return ok(Ast.Expr.TypeName(node))
  end

  if parts.size == 2 and Resolve.local_enum?(cx, parts[0])
    return ok(variant(node.id, Resolve.identity(cx, parts[0]), parts[1], [], [], node.span))
  elsif parts.size == 2 and Resolve.named_enum?(cx, parts[0])
    enum_name = try Resolve.resolve(cx, parts[0], Resolve.Want.Enum, node.span, false)
    return ok(variant(node.id, enum_name, parts[1], [], [], node.span))
  elsif parts.size == 2 and ENUMS.has_key?(parts[0])
    return ok(variant(node.id, parts[0], parts[1], [], [], node.span))
  end

  constant = Resolve.constant_identity(cx, node.name)
  if parts.size == 1 and constant != ""
    return ok(Ast.Expr.ConstRef(Ast.ConstRef(id: node.id, name: constant, span: node.span)))
  end

  alias_constant = Resolve.alias_constant_identity(cx, node.name)
  if alias_constant != ""
    member = member_only(node, parts[parts.size - 1])
    return ok(Ast.Expr.ConstRef(Ast.ConstRef(id: node.id, name: alias_constant, span: member)))
  end

  if parts.size == 1 and Resolve.unknown_constant?(cx, node.name)
    return error(Resolve.unknown_constant_failure(cx, node.name, node.span))
  end

  name = try Resolve.resolve(cx, node.name, Resolve.Want.Type, node.span, true)
  ok(Ast.Expr.TypeName(node.with(name: name)))
end

# The span of the member in `Alias.NAME`, so that a rename of the constant keeps the alias (as for `Alias.f(...)`).
# The node comes from `parse_qualified_member`, whose span ends at the member.
def member_only(node: Ast.TypeName, member: String) -> Source.Span
  stop = node.span.stop
  start = Source.Position(offset: stop.offset - member.length, line: stop.line, column: stop.column - member.length)
  Source.Span(start: start, stop: stop)
end

def variant(
  id: Int,
  enum_name: String,
  variant_name: String,
  args: List[Ast.Expr],
  named: List[Ast.NamedArg],
  span: Source.Span,
) -> Ast.Expr
  Ast.Expr.EnumConstructor(
    Ast.EnumConstructor(
      id: id,
      enum_name: enum_name,
      variant_name: variant_name,
      args: args,
      named: named,
      span: span,
    ),
  )
end

# Name(field: value) builds a struct, unless the name is a variant (Enum.Variant, or Alias.Enum.Variant): that is an
# enum constructor with named arguments, which the checker refuses.
def rewrite_construct(cx: Resolve.Context, node: Ast.Construct) -> Result[Ast.Expr]
  parts = node.type_name.split(".")
  if parts.size == 2 and Resolve.local_enum?(cx, parts[0])
    return ok(
      variant(node.id, Resolve.identity(cx, parts[0]), parts[1], [], try rewrite_named(cx, node.args), node.span),
    )
  elsif parts.size == 2 and Resolve.named_enum?(cx, parts[0])
    enum_name = try Resolve.resolve(cx, parts[0], Resolve.Want.Enum, node.span, false)
    return ok(variant(node.id, enum_name, parts[1], [], try rewrite_named(cx, node.args), node.span))
  elsif parts.size == 2 and ENUMS.has_key?(parts[0])
    return ok(variant(node.id, parts[0], parts[1], [], try rewrite_named(cx, node.args), node.span))
  elsif parts.size == 3 and exported_enum?(cx, parts[0], parts[1])
    name = try Resolve.resolve(cx, "#{parts[0]}.#{parts[1]}", Resolve.Want.Enum, node.span, false)
    return ok(variant(node.id, name, parts[2], [], try rewrite_named(cx, node.args), node.span))
  elsif parts.size == 4 and block_enum?(cx, parts[0], parts[1], parts[2])
    name = try Resolve.resolve(cx, "#{parts[0]}.#{parts[1]}.#{parts[2]}", Resolve.Want.Enum, node.span, false)
    return ok(variant(node.id, name, parts[3], [], try rewrite_named(cx, node.args), node.span))
  end

  name = try Resolve.resolve(cx, node.type_name, Resolve.Want.Type, node.span, false)
  args = try rewrite_named(cx, node.args)
  ok(Ast.Expr.Construct(node.with(type_name: name, args: args)))
end

def exported_enum?(cx: Resolve.Context, alias: String, name: String) -> Bool
  target = cx.me.aliases.get(alias, "")
  target != "" and Resolve.exports_enum?(cx.modules[target], name)
end

# True when `Alias.Block.Name` is an enum that the module block `Block`, exported by the module under `Alias`, exports.
def block_enum?(cx: Resolve.Context, alias: String, block: String, name: String) -> Bool
  key = Resolve.aliased_block(cx, alias, block)
  key != "" and Resolve.exports_enum?(cx.modules[key], name)
end
