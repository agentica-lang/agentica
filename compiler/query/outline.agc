## `agentica outline` as a stage (docs/grammar/06b-builtins.md): the text of one file in, its imports and
## top-level declarations out, or the first lexer or parser diagnostic. The file is only lexed and parsed, so a
## missing import cannot make it fail, except that a file which re-exports a name is linked to find the original
## declaration (docs/doc_origins.agc), and one with `@Derive(...)` above a struct to find the derived methods; a file
## that does not link lists neither. The declarations are the items of `agentica doc` (docs/doc_model.agc), private
## ones included, so the signatures, docs and summaries of the two commands cannot drift.

import Diag from "../diagnostics/diagnostic"
import Docs from "../docs/doc"
import Model from "../docs/doc_model"
import Origins from "../docs/doc_origins"
import Signature from "../docs/signature"
import Declarations from "../modules/declarations"
import Env from "../modules/link_env"
import Linker from "../modules/linker"
import Ast from "../syntax/ast"
import T from "../syntax/types"

## What a file declares: its doc, its imports and its other declarations, each in source order.
struct Outline
  doc: Optional[String]
  imports: List[Ast.ImportDecl]
  items: List[Model.Item]
end

## The outline of the file at `path`, whose text is `text`, or the first lexer or parser diagnostic. Only a file that
## re-exports something (docs/doc_origins.agc) or has `@Derive(...)` above a struct reads its imports, in one link.
def of_file(settings: Env.Settings, path: String, text: String) -> Diag.Outcome[Outline]
  case Docs.parse(text)
    Diag.Outcome.Failed(problem) -> Diag.Outcome.Failed(problem)
    Diag.Outcome.Done(program) ->
      linked: Optional[Linker.Linked] = none
      if Origins.reexports?(path, program) or derives?(program.declarations)
        linked = Origins.link(settings, path)
      end

      items = Model.declared_through(program, text, Origins.of_link(path, program, linked))
      Diag.Outcome.Done(
        Outline(
          doc: Model.cleaned(program.module_doc),
          imports: imports_of(program),
          items: with_derived(linked, items),
        ),
      )
  end
end

private

# The import declarations, in source order. An import is a top-level declaration like the others in the tree.
def imports_of(program: Ast.Program) -> List[Ast.ImportDecl]
  imports: List[Ast.ImportDecl] = []
  for declaration in program.declarations
    case declaration
      Ast.Decl.Import(node) -> imports = imports.push(node)
      Ast.Decl.Reexport(_) -> imports = imports
      Ast.Decl.Export(_) -> imports = imports
      Ast.Decl.Function(_) -> imports = imports
      Ast.Decl.Struct(_) -> imports = imports
      Ast.Decl.Enum(_) -> imports = imports
      Ast.Decl.TypeAlias(_) -> imports = imports
      Ast.Decl.Resource(_) -> imports = imports
      Ast.Decl.Constant(_) -> imports = imports
      Ast.Decl.Module(_) -> imports = imports
    end
  end

  imports
end

# The items with the derived methods of each struct, the structs of module blocks too, from the link of the file; none
# when it was not linked or did not link.
def with_derived(linked: Optional[Linker.Linked], items: List[Model.Item]) -> List[Model.Item]
  case linked
    some(found) ->
      methods = derived_of(found)
      items.map do |item: Model.Item| attached(item, "", methods) end
    none -> items
  end
end

def derives?(declarations: List[Ast.Decl]) -> Bool
  for decl in declarations
    case Declarations.unwrap(decl)
      Ast.Decl.Struct(node) ->
        return true if node.attributes.any? do |attribute: Ast.Attribute| attribute.name == "Derive" end
      Ast.Decl.Module(node) -> return true if derives?(node.declarations)
      _ -> next
    end
  end

  false
end

# The derived methods of each struct of the root file, by `Block|Struct` ("" for the block of a top-level struct):
# for each name of its `@Derive(...)`, in order, the functions of that group, in the order of their file.
def derived_of(linked: Linker.Linked) -> Map[String, List[Model.Derived]]
  groups: Map[String, List[Model.Derived]] = {}
  for module in linked.modules
    for decl in module.parsed.declarations
      case Declarations.unwrap(decl)
        Ast.Decl.Function(node) ->
          for attribute in node.attributes
            if attribute.name == "Derivation" and attribute.args.size == 1
              key = module.prefix + attribute.args[0].name
              method = Model.Derived(
                name: node.name,
                kind: method_kind(node),
                group: "",
                signature: Signature.function_text(node, module.text),
              )

              groups = groups.put(key, groups.get(key, []).push(method))
            end
          end

        _ -> next
      end
    end
  end

  home = Linker.home_key(linked.modules[0])
  out: Map[String, List[Model.Derived]] = {}
  for module in linked.modules
    next if Linker.home_key(module) != home

    for decl in module.declarations
      case decl
        Ast.Decl.Struct(node) ->
          methods: List[Model.Derived] = []
          for attribute in node.attributes
            next if attribute.name != "Derive"

            for arg in attribute.args
              methods = methods.concat(
                groups.get(arg.linked, []).map do |method: Model.Derived| method.with(group: arg.name) end,
              )
            end
          end

          out = out.put("#{module.block}|#{T.display_name(node.name)}", methods)
        _ -> next
      end
    end
  end

  out
end

# `value` for a function whose one parameter is a value of its type parameter, `type` for one called on the struct's
# name.
def method_kind(node: Ast.FunctionDecl) -> String
  value = (
    node.type_parameters.size == 1 and
    node.params.size == 1 and
    node.params[0].type.name == node.type_parameters[0] and
    node.params[0].type.args.empty?
  )

  return "value" if value

  "type"
end

# The item with the derived methods of its struct, and those of the structs of a module block.
def attached(item: Model.Item, block: String, found: Map[String, List[Model.Derived]]) -> Model.Item
  case item.detail
    Model.Detail.Struct(_) -> item.with(derived: found.get("#{block}|#{item.name}", []))
    Model.Detail.Module(inner) ->
      item.with(detail: Model.Detail.Module(inner.map do |each: Model.Item| attached(each, item.name, found) end))
    _ -> item
  end
end
