## The answers of the stages as the plain data of model.agc: the declarations of `agentica doc`, the outline of a file
## and the answers of `type-at`, `symbol` and `refs`. The files an answer names are given by the caller
## (query_files.agc, `display`).

import Builtins from "../catalog/builtins"
import CatalogJson from "../catalog/catalog_json"
import RubyForm from "../check/ruby_form"
import DiagnosticModel from "../diagnostics/diagnostic_model"
import Problems from "../diagnostics/problem"
import DocModel from "../docs/doc_model"
import Definitions from "../query/definitions"
import Outline from "../query/outline"
import Position from "../query/query_position"
import Refs from "../query/refs"
import Symbol from "../query/symbol"
import SymbolLink from "../query/symbol_link"
import TypeAt from "../query/type_at"
import Ast from "../syntax/ast"
import Source from "../syntax/source"
import Model from "model"

## The declaration `declared` of a module as plain data.
def item(declared: DocModel.Item) -> Model.Item
  parameters: List[Model.Parameter] = []
  result = ""
  fields: List[Model.Field] = []
  variants: List[Model.Variant] = []
  items: List[Model.Item] = []
  case declared.detail
    DocModel.Detail.Function(found, written) ->
      parameters = found.map do |parameter: DocModel.Parameter|
        Model.Parameter(name: parameter.name, type: parameter.type, default: text(parameter.default))
      end

      result = written
    DocModel.Detail.Struct(members) ->
      fields = members.map do |member: DocModel.Field|
        Model.Field(
          name: member.name,
          name_range: DiagnosticModel.range_of(member.name_span),
          type: member.type,
          default: text(member.default),
          doc: text(member.doc),
        )
      end

    DocModel.Detail.Enum(found) ->
      variants = found.map do |variant: DocModel.Variant|
        Model.Variant(
          name: variant.name,
          name_range: DiagnosticModel.range_of(variant.name_span),
          payload: variant.payload,
          doc: text(variant.doc),
        )
      end

    DocModel.Detail.Module(found) -> items = found.map do |inner: DocModel.Item| item(inner) end
    DocModel.Detail.Plain -> parameters = parameters
  end

  Model.Item(
    kind: declared.kind,
    name: declared.name,
    name_range: DiagnosticModel.range_of(declared.name_span),
    exported: declared.exported,
    signature: declared.signature,
    summary: text(DocModel.summary(declared.doc)),
    doc: text(declared.doc),
    range: DiagnosticModel.range_of(declared.span),
    parameters: parameters,
    result: result,
    fields: fields,
    variants: variants,
    items: items,
    private_range: declared.private_line.map { |span: Source.Span| [DiagnosticModel.range_of(span)] }.unwrap_or([]),
    reexport: declared.reexport,
    derived: declared.derived.map do |found: DocModel.Derived|
      Model.Derived(name: found.name, kind: found.kind, group: found.group, signature: found.signature)
    end,
  )
end

## The answer of `check` for `file`, the name the answer gives it: passed when there is no diagnostic.
def checked(file: String, diagnostics: List[DiagnosticModel.Diagnostic]) -> Model.Checked
  Model.Checked(version: CHECKED_VERSION, file: file, passed: diagnostics.size == 0, diagnostics: diagnostics)
end

## The answer of `lint` for `file`, the name the answer gives it, with the suggestions `found`.
def linted(file: String, found: List[Problems.Problem]) -> Model.Linted
  Model.Linted(version: LINTED_VERSION, file: file, suggestions: found.map(&DiagnosticModel.of_problem))
end

## The outline `outlined` of the file that the answer calls `file`.
def outline(file: String, outlined: Outline.Outline) -> Model.Outline
  Model.Outline(
    version: OUTLINE_VERSION,
    file: file,
    doc: text(outlined.doc),
    imports: outlined.imports.map do |declaration: Ast.ImportDecl| import_of(declaration) end,
    items: outlined.items.map do |found: DocModel.Item| item(found) end,
  )
end

## The answer `found` for the position `asked`. `file` is the name the answer gives the file of the position, and
## `home` the one it gives the file of the definition.
def type_at(file: String, asked: Position.Asked, found: TypeAt.Answer, home: String) -> Model.TypeAt
  help = JSON.null()
  signatures: List[String] = []
  case found.builtin
    some(entry) ->
      help = CatalogJson.builtin(entry, &RubyForm.signature)
      signatures = Builtins.signature(entry).split("\n")
    none -> help = help
  end

  Model.TypeAt(
    version: TYPE_AT_VERSION,
    position: Model.Place(file: file, line: asked.line, column: asked.column),
    kind: found.kind,
    text: found.text,
    type: found.type,
    range: DiagnosticModel.range_of(found.span),
    definition: definition_of(found.definition, home),
    help: help,
    signatures: signatures,
    partial: false,
    diagnostics: [],
  )
end

## The answer `found` for `query`. Each match and skipped file is already named as the answer names it.
def symbols(query: String, found: Symbol.Answer) -> Model.Symbols
  Model.Symbols(
    version: SYMBOL_VERSION,
    query: query,
    matches: found.matches.map do |match: Symbol.Match| symbol(match) end,
    skipped: found.skipped.map do |left: SymbolLink.Skipped| skipped_of(left) end,
  )
end

## The answer `found` of `refs` for `query`, with the roots left out. `names` gives the name the answer gives each file
## (a file it does not hold keeps the name the linker gives it).
def refs(
  query: String,
  found: Refs.Answer,
  skipped: List[SymbolLink.Skipped],
  names: Map[String, String],
) -> Model.Refs
  definition: List[Model.Symbol] = []
  case found.definition
    some(declared) -> definition = [symbol(declared.with(file: names.get(declared.file, declared.file)))]
    none -> definition = definition
  end

  Model.Refs(
    version: REFS_VERSION,
    query: query,
    definition: definition,
    builtin: found.builtin,
    references: found.references.map do |use: Refs.Reference|
      Model.Reference(
        kind: use.kind,
        function: use.function,
        file: names.get(use.file, use.file),
        range: DiagnosticModel.range_of(use.span),
      )
    end,
    skipped: skipped.map do |left: SymbolLink.Skipped| skipped_of(left) end,
    partial: false,
    diagnostics: [],
  )
end

## The text of an optional one. The docs and defaults of an item have been through `DocModel.cleaned`, which turns a
## blank one into `none`, and an alias is never empty, so absent and "" mean the same.
def text(value: Optional[String]) -> String = value.unwrap_or("")

private

# The version of each shape.
OUTLINE_VERSION = 1
TYPE_AT_VERSION = 1
CHECKED_VERSION = 1
LINTED_VERSION = 1
SYMBOL_VERSION = 1
REFS_VERSION = 1

def skipped_of(left: SymbolLink.Skipped) -> Model.Skipped
  Model.Skipped(file: left.file, diagnostic: DiagnosticModel.of_problem(left.problem))
end

# `alias` is the empty text for an import with a list of names.
def import_of(declaration: Ast.ImportDecl) -> Model.Import
  names = declaration.names.map do |name: Ast.ImportName|
    Model.ImportName(name: name.name, local: name.local, range: DiagnosticModel.range_of(name.span))
  end

  Model.Import(
    path: declaration.path,
    alias: text(declaration.alias),
    names: names,
    range: DiagnosticModel.range_of(declaration.span),
  )
end

def symbol(match: Symbol.Match) -> Model.Symbol
  type = ""
  payload: List[String] = []
  help = JSON.null()
  signatures: List[String] = []
  case match.extra
    Symbol.Extra.Declared -> type = type
    Symbol.Extra.Field(written) -> type = written
    Symbol.Extra.Variant(types) -> payload = types
    Symbol.Extra.Builtin(entry) ->
      help = CatalogJson.builtin(entry, &RubyForm.signature)
      signatures = Builtins.signature(entry).split("\n")
  end

  Model.Symbol(
    kind: match.kind,
    name: match.name,
    owner: match.owner,
    module: match.file,
    exported: match.exported,
    signature: match.signature,
    doc: text(match.doc),
    range: DiagnosticModel.range_of(match.span),
    name_range: DiagnosticModel.range_of(match.name_span),
    type: type,
    payload: payload,
    help: help,
    signatures: signatures,
  )
end

def definition_of(definition: Optional[Definitions.Definition], home: String) -> List[Model.Definition]
  case definition
    none -> []
    some(found) ->
      [
        Model.Definition(
          kind: found.kind,
          name: found.name,
          file: home,
          range: DiagnosticModel.range_of(found.span),
          name_range: DiagnosticModel.range_of(found.name_span),
          signature: found.signature,
          doc: text(found.doc),
        ),
      ]
  end
end
