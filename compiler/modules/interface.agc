## The interface digest of a module: a SHA-256 of what the check of an importer can read of its text. While it stays
## the same, an edit of the module cannot change what the check says of the bodies of its importers (check_cache.agc),
## so what is left out here must be nothing that such a check reads. What it reads, and where the digest has it:
##
## - the import lines, re-exports, `private`, and the files the imports reach (Modules.shape_of): they say what a name
##   of the text means, and `digest` holds the interfaces of the imports too, for a type that comes from further down;
## - the signature of each function: parameters, defaults with the lines of a heredoc, result, attributes
##   (`@Derivation`), and the whole of an extern one;
## - structs, enums and aliases, private ones too, with fields, defaults, `private` and attributes (`@Derive`);
## - constants with their values, private ones too: a default, a timeout or another constant reads them;
## - the whole of each generic function and of each function of the file that it calls: a template is checked again for
##   each instance, and the JSON and field needs are read from the body (Checker.json_needs);
## - the whole text of a file with a module block, whose functions are not told apart here;
## - what the manifest, the package and the native libraries say of the file (Modules.origin_text, in the shape).
##
## The code of an importer is made from the same facts, and a compile that keeps it (app/kept_build.agc) has only one
## more in its key, where the defaults are written. So the digest holds each text that ends in the code of a caller,
## also one that no check looks at, such as the value of a default.
##
## Left out are the body of a function that is not generic, the private functions that no generic one calls, and the
## blank lines and comments between declarations. An importer reads neither. No position is in the digest: a problem
## is never kept, so its place always comes from the present text. The problems of the module itself (a body, a style
## rule, an unused name) are not in the interface: the proof of a root asks each file for them (check_proof.agc).

import Ast from "../syntax/ast"
import CheckCache from "check_cache"
import Declarations from "declarations"

## The digest of what `text`, which `program` is the parse of, shows by itself, without its imports.
def of_text(text: String, program: Ast.Program) -> String
  declarations = program.declarations
  return CheckCache.text_digest(text) if Declarations.modules_of(declarations).size > 0

  whole = CheckCache.with_callees(declarations, generic_names(declarations))
  pieces: List[String] = []
  at = 0
  heredoc = false
  for wrapped in declarations
    span = Declarations.span_of(wrapped)
    # The struct that an extern function gives has the span of the function.
    if span.start.offset > at
      pieces = pieces.push(between(text.slice(at, span.start.offset - at), heredoc))
    end

    written = text.slice(span.start.offset, span.stop.offset - span.start.offset)
    pieces = pieces.push(shown(written, wrapped, whole))
    # The lines of a heredoc come after the span of the declaration that opens it.
    heredoc = written.include?("<<")
    at = span.stop.offset
  end

  pieces = pieces.push(between(text.slice(at, text.length - at), heredoc))
  framed = pieces.select(&present?).map(&CheckCache.piece)
  CheckCache.text_digest(framed.join(""))
end

## The interface digest of a file: its shape, what its text shows (`of_text`) and the interface digests of the files it
## imports, in the order of its import lines.
def digest(shape: String, own: String, imported: List[String]) -> String
  CheckCache.tree_digest("interface #{shape}", own, imported)
end

private

def present?(piece: String) -> Bool = piece != ""

def generic_names(declarations: List[Ast.Decl]) -> Set[String]
  names: List[String] = []
  for wrapped in declarations
    case Declarations.unwrap(wrapped)
      Ast.Decl.Function(node) if node.type_parameters.size > 0 -> names = names.push(node.name)
      _ -> next
    end
  end

  Set.new(names)
end

# What an importer can see of the declaration `written`: nothing of a private function, the signature of another one,
# and the whole of the functions of `whole`, of an extern function and of anything else.
def shown(written: String, wrapped: Ast.Decl, whole: Set[String]) -> String
  case Declarations.unwrap(wrapped)
    Ast.Decl.Function(node) if !whole.include?(node.name) and node.native.none? ->
      return "" if CheckCache.droppable?(wrapped, node)

      start = Declarations.span_of(wrapped).start.offset
      header = written.slice(0, node.result.span.stop.offset - start)
      return header if !header.include?("<<")
      return written if node.body.empty?

      # The lines of a heredoc come after the header and before the first statement.
      written.slice(0, Ast.stmt_span(node.body[0]).start.offset - start)
    _ -> written
  end
end

# The lines between two declarations that are code (`private`, an attribute, the head of an extern block), or all of
# them when they may be those of a heredoc.
def between(lines: String, heredoc: Bool) -> String
  return lines if heredoc

  code = lines.split("\n").map(&stripped).select do |line: String| line != "" and !line.start_with?("#") end
  code.join("\n")
end

def stripped(line: String) -> String = line.strip
