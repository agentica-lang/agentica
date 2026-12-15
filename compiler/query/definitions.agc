## Where the declaration of an expression is (docs/grammar/06b-builtins.md): the function a call names, the
## variant of an enum constructor, the struct of a construction, the field of a field access, a constant. The
## names of the linked program are unique (`@N::name` for a file that is not the root), so one scan of its declarations
## finds the declaration. A builtin has no declaration here, so it has no definition, except a builtin type that a std/
## module re-exports (`export HttpWire.Request`) and its fields and variants: they are defined at that `export` line,
## as `symbol` lists them. A local is not in the
## declarations: `of_local` makes its definition from the binding that query/locals.agc found. A definition carries
## the `##` doc and the signature of its declaration, read from the file as the parser gave it
## (`LinkedModule.parsed`), because the linker drops the doc of an `export`.

import State from "../check/check_state"
import Model from "../docs/doc_model"
import Origins from "../docs/doc_origins"
import Signature from "../docs/signature"
import Declarations from "../modules/declarations"
import Linker from "../modules/linker"
import Ast from "../syntax/ast"
import Source from "../syntax/source"
import T from "../syntax/types"
import {REEXPORTED_TYPES} from "../syntax/types"
import Locals from "locals"

## A declaration found: its `kind` (`function`, `struct`, `enum`, `variant`, `field` or `constant`; `parameter`,
## `local`, `loop` or `pattern` for a local; `alias` is for the name of a type alias; `module` for an imported file),
## its name as the file wrote it, and the file (the `file` of its LinkedModule), the whole declaration and its name
## (for a local, the binding node and the name; see `of_local`). `doc` is the whole `##` text or `none`; `signature` is
## the one line `agentica doc` gives the declaration (`make(name: String) -> User`), `name: Type` for a field and
## `Circle(Float)` for a variant. `exported` is whether the file exports the declaration, or the struct or enum a field
## or variant belongs to; a local is not.
struct Definition
  kind: String
  name: String
  file: String
  span: Source.Span
  name_span: Source.Span
  doc: Optional[String]
  signature: String
  exported: Bool
end

## The definition of what `expr` names, or `none`. `types` is `Checked.types`: the struct of a field access is the type
## of its target. `resolved` is `Checked.resolved`: a method call that the checker resolved to a call of an `Fn` field
## names that field; any other method call is a builtin and has no definition.
def of_expr(
  modules: List[Linker.LinkedModule],
  types: List[T.Type],
  resolved: Map[Int, State.Resolved],
  expr: Ast.Expr,
) -> Optional[Definition]
  case expr
    Ast.Expr.Call(node) -> top_level(modules, node.name)
    Ast.Expr.FunctionRef(node) -> top_level(modules, node.name)
    Ast.Expr.Construct(node) -> top_level(modules, node.type_name)
    # `type-at` does not reach this arm: the checker records no type for a TypeName, and the name of a type is answered
    # from its site (query/type_at.agc).
    Ast.Expr.TypeName(node) -> top_level(modules, node.name)
    Ast.Expr.ConstRef(node) -> top_level(modules, node.name)
    Ast.Expr.EnumConstructor(node) -> of_variant(modules, node.enum_name, node.variant_name)
    Ast.Expr.FieldAccess(node) ->
      derived = derived_method(modules, resolved, node.id)
      return derived if derived.some?

      of_field(modules, owner_name(types, node.target, node.safe), node.name)
    Ast.Expr.MethodCall(node) ->
      if State.field_call?(resolved, node.id)
        return of_field(modules, owner_name(types, node.target, node.safe), node.name)
      end

      derived_method(modules, resolved, node.id)
    _ -> none
  end
end

## A method that the checker resolved to a function of the program, as a derived method (`@Derive`) is: the std/derive
## function; `none` for a builtin method.
def derived_method(
  modules: List[Linker.LinkedModule],
  resolved: Map[Int, State.Resolved],
  id: Int,
) -> Optional[Definition]
  case resolved.get(id)
    some(State.Resolved.Call(name, _)) -> top_level(modules, name)
    some(State.Resolved.TypeCall(name, _)) -> top_level(modules, name)
    _ -> none
  end
end

## The definition of the top-level declaration with the linked name `name` (a function, struct, enum, alias or
## constant), or `none` for a builtin, which no file declares. A builtin type that a std/ module of the program
## re-exports is defined at its `export` line.
def of_name(modules: List[Linker.LinkedModule], name: String) -> Optional[Definition] = top_level(modules, name)

## The definition of the field `name` of the struct with the linked name `owner`, or `none`.
def of_field(modules: List[Linker.LinkedModule], owner: String, name: String) -> Optional[Definition]
  found = find(modules, owner)
  return field(found, name) if found.some?

  reexported_member(modules, owner, name)
end

## The definition of the variant `name` of the enum with the linked name `owner`, or `none`.
def of_variant(modules: List[Linker.LinkedModule], owner: String, name: String) -> Optional[Definition]
  found = find(modules, owner)
  return variant(found, name) if found.some?

  reexported_member(modules, owner, name)
end

## The file `module` that the root file imports under `alias` with the import `line`: the definition of the alias is
## the start of the file, its signature the import line and its doc the `##` text that starts the file.
def of_module(module: Linker.LinkedModule, alias: String, line: String) -> Definition
  first = Source.Position(offset: 0, line: 1, column: 1)
  start = Source.Span(start: first, stop: first)
  made(
    "module",
    alias,
    module,
    start,
    start,
    Described(doc: Model.cleaned(module.parsed.module_doc), signature: line, exported: true),
  )
end

## The definition of a local: the binding site, with `kind` `parameter`, `local`, `loop` or `pattern` (see
## Locals.Local), and the name and the type as the file writes it (`total: Int`) for a signature and no doc. `span` is
## the binding node when it has one (the whole parameter or assignment), else the name (`loop` and `pattern`);
## `name_span` is the name.
def of_local(module: Linker.LinkedModule, local: Locals.Local, type_text: String) -> Definition
  made(
    local.kind,
    local.name,
    module,
    local.span,
    local.name_span,
    Described(doc: none, signature: "#{local.name}: #{type_text}", exported: false),
  )
end

private

# A top-level declaration of the linked program and the module it is in.
struct Found
  module: Linker.LinkedModule
  declaration: Ast.Decl
end

# What the parsed file says about a declaration: its doc and its signature.
struct Described
  doc: Optional[String]
  signature: String
  exported: Bool
end

# A builtin type that the std/ module `module` re-exports: its `item` is the catalog's, placed at the `export` line
# (docs/doc_origins.agc).
struct Reexported
  module: Linker.LinkedModule
  item: Model.Item
end

# The struct that a member is read from: the type of the target, or the one inside its Optional for `&.`.
def owner_name(types: List[T.Type], target: Ast.Expr, safe: Optional[Source.Span]) -> String
  type = target_type(types, target)
  return T.name(T.item(type)) if safe.some?

  T.name(type)
end

# The type recorded for the target of a field access; Unknown when there is none.
def target_type(types: List[T.Type], target: Ast.Expr) -> T.Type
  id = Ast.expr_id(target)
  return types[id] if id < types.size

  T.Type.Unknown
end

def top_level(modules: List[Linker.LinkedModule], name: String) -> Optional[Definition]
  case find(modules, name)
    some(found) -> some(whole(found))
    none ->
      case reexported(modules, name)
        some(placed) ->
          item = placed.item
          some(exported(item.kind, item.name, placed.module.file, item.span, item.name_span, item.doc, item.signature))
        none -> none
      end
  end
end

# The std/ module of `modules` that re-exports the builtin type `name` (`HttpWire.Request`, a key of REEXPORTED_TYPES)
# and the type's item there, or `none`.
def reexported(modules: List[Linker.LinkedModule], name: String) -> Optional[Reexported]
  return none if !REEXPORTED_TYPES.has_key?(name)

  for module in modules
    for decl in Declarations.reexports_of(module.parsed.declarations)
      next if "#{decl.alias}.#{decl.name}" != name

      at = decl.name_span.start.offset
      for item in Model.declared_through(module.parsed, module.text, Origins.builtin_items(module.key, module.parsed))
        return some(Reexported(module: module, item: item)) if item.name_span.start.offset == at
      end
    end
  end

  none
end

# The field or variant `name` of the builtin type `owner` that a std/ module re-exports, at the `export` line of the
# type; `none` when the program re-exports no such type or it has no such member.
def reexported_member(modules: List[Linker.LinkedModule], owner: String, name: String) -> Optional[Definition]
  case reexported(modules, owner)
    none -> none
    some(placed) ->
      file = placed.module.file
      case placed.item.detail
        Model.Detail.Struct(fields) ->
          for field in fields
            if field.name == name
              signature = "#{field.name}: #{field.type}"
              return some(exported("field", name, file, field.span, field.name_span, field.doc, signature))
            end
          end

        Model.Detail.Enum(variants) ->
          for variant in variants
            if variant.name == name
              signature = Signature.variant_text(variant.name, variant.payload)
              return some(exported("variant", name, file, variant.span, variant.name_span, variant.doc, signature))
            end
          end

        Model.Detail.Function(_, _) -> return none
        Model.Detail.Module(_) -> return none
        Model.Detail.Plain -> return none
      end

      none
  end
end

# The definition of something that a file exports, with what its item says.
def exported(
  kind: String,
  name: String,
  file: String,
  span: Source.Span,
  name_span: Source.Span,
  doc: Optional[String],
  signature: String,
) -> Definition
  Definition(
    kind: kind,
    name: name,
    file: file,
    span: span,
    name_span: name_span,
    doc: doc,
    signature: signature,
    exported: true,
  )
end

# The first declaration with the linked name `name`; `none` for a builtin, which no file declares.
def find(modules: List[Linker.LinkedModule], name: String) -> Optional[Found]
  return none if name == ""

  for module in modules
    for declaration in module.declarations
      return some(Found(module: module, declaration: declaration)) if declared_name(declaration) == name
    end
  end

  none
end

def declared_name(declaration: Ast.Decl) -> String
  case declaration
    Ast.Decl.Function(node) -> node.name
    Ast.Decl.Struct(node) -> node.name
    Ast.Decl.Enum(node) -> node.name
    Ast.Decl.TypeAlias(node) -> node.name
    Ast.Decl.Resource(node) -> node.name
    Ast.Decl.Constant(node) -> node.name
    Ast.Decl.Import(_) -> ""
    Ast.Decl.Reexport(_) -> ""
    Ast.Decl.Export(_) -> ""
    Ast.Decl.Module(_) -> ""
  end
end

# Imports, exports and module blocks are not in the linked program and have no name, so `find` never gives them; their
# arms keep the case complete.
def whole(found: Found) -> Definition
  module = found.module
  case found.declaration
    Ast.Decl.Function(node) -> top("function", node.name, module, node.span, node.name_span)
    Ast.Decl.Struct(node) -> top("struct", node.name, module, node.span, node.name_span)
    Ast.Decl.Enum(node) -> top("enum", node.name, module, node.span, node.name_span)
    Ast.Decl.TypeAlias(node) -> top("alias", node.name, module, node.span, node.name_span)
    Ast.Decl.Resource(node) -> top("resource", node.name, module, node.span, node.name_span)
    Ast.Decl.Constant(node) -> top("constant", node.name, module, node.span, node.name_span)
    Ast.Decl.Import(node) -> made("import", "", module, node.span, node.span, nothing_said())
    Ast.Decl.Reexport(node) -> made("export", "", module, node.span, node.span, nothing_said())
    Ast.Decl.Export(node) -> made("export", "", module, node.span, node.span, nothing_said())
    Ast.Decl.Module(node) -> made("module", "", module, node.span, node.name_span, nothing_said())
  end
end

def variant(found: Optional[Found], name: String) -> Optional[Definition]
  case found
    none -> none
    some(at) ->
      case at.declaration
        Ast.Decl.Enum(node) ->
          for item in node.variants
            if item.name == name
              said = of_member(at.module, node.name, name)
              return some(made("variant", name, at.module, item.span, item.name_span, said))
            end
          end

          none
        _ -> none
      end
  end
end

def field(found: Optional[Found], name: String) -> Optional[Definition]
  case found
    none -> none
    some(at) ->
      case at.declaration
        Ast.Decl.Struct(node) ->
          for item in node.fields
            if item.name == name
              said = of_member(at.module, node.name, name)
              return some(made("field", name, at.module, item.span, item.name_span, said))
            end
          end

          none
        _ -> none
      end
  end
end

# The name as its own file wrote it, without the "@N::" prefix of the linked name.
def made(
  kind: String,
  linked: String,
  module: Linker.LinkedModule,
  span: Source.Span,
  name_span: Source.Span,
  said: Described,
) -> Definition
  Definition(
    kind: kind,
    name: T.display_name(linked),
    file: module.file,
    span: span,
    name_span: name_span,
    doc: said.doc,
    signature: said.signature,
    exported: said.exported,
  )
end

# A declaration of the top level, with the doc and signature the parsed file gives it.
def top(
  kind: String,
  linked: String,
  module: Linker.LinkedModule,
  span: Source.Span,
  name_span: Source.Span,
) -> Definition
  made(kind, linked, module, span, name_span, of_item(module, linked))
end

def nothing_said() -> Described = Described(doc: none, signature: "", exported: false)

# The doc and signature of the top-level declaration with the linked name `linked`, from the parsed file.
def of_item(module: Linker.LinkedModule, linked: String) -> Described
  name = T.display_name(linked)
  for item in Model.declared(module.parsed, module.text)
    return Described(doc: item.doc, signature: item.signature, exported: item.exported) if item.name == name
  end

  nothing_said()
end

# The doc and signature of a field of the struct, or a variant of the enum, `owner` (a linked name).
def of_member(module: Linker.LinkedModule, owner: String, name: String) -> Described
  owner_name = T.display_name(owner)
  for item in Model.declared(module.parsed, module.text)
    if item.name == owner_name
      case item.detail
        Model.Detail.Struct(fields) ->
          for field in fields
            if field.name == name
              return Described(doc: field.doc, signature: "#{field.name}: #{field.type}", exported: item.exported)
            end
          end

        Model.Detail.Enum(variants) ->
          for variant in variants
            if variant.name == name
              return Described(
                doc: variant.doc,
                signature: Signature.variant_text(variant.name, variant.payload),
                exported: item.exported,
              )
            end
          end

        Model.Detail.Function(_, _) -> return nothing_said()
        Model.Detail.Module(_) -> return nothing_said()
        Model.Detail.Plain -> return nothing_said()
      end
    end
  end

  nothing_said()
end
