## The pages of `agentica doc DIR -o OUT` (issue 469): one Markdown page for each module of a folder and an `index.md`
## that lists them. A page is the module doc, then each export in source order as a heading with its name, its
## signature in a code block, its doc, the fields of a struct or the variants of an enum (as `agentica doc` prints
## them, doc_text.agc), a line that links the names of the signature to their pages, and a link to its source line.
## The index is the README of the folder, when there is one, then the modules with the first paragraph of each doc.
##
## A name links when the module can name it: an export of the module itself (`Item`), a module of the folder that it
## imports with an alias (`Deep.Item`, to an export of that module) or a name of an import list (`{Item}`), and a
## module of `std/` it imports (`Http.Request`), to the page of that module on the site. Builtin types and names of
## packages (`pkg/`) are not linked. Everything here is pure: app/cli_doc.agc reads the files and writes the pages.

import Ast from "../syntax/ast"
import Declarations from "../modules/declarations"
import Paths from "../modules/import_path"
import Model from "doc_model"
import DocText from "doc_text"

## The site that std/ names link to.
SITE_LIBRARY = "https://www.agentica-lang.com/agentica/library/"

## The page of each std/ module on the site, under SITE_LIBRARY. tests/test_spec_doc_site.py checks that every public
## module of stdlib/MODULES has a row and that each page exists in site/content/library/.
STD_PAGES = {
  "std/actor": "concurrency/actor",
  "std/analysis": "analysis",
  "std/archive": "io-and-system/archive",
  "std/bdd": "testing/bdd",
  "std/binary": "text-and-data/binary",
  "std/cache": "concurrency/cache",
  "std/code": "io-and-system/code",
  "std/cookie": "text-and-data/cookie",
  "std/derive": "text-and-data/derive",
  "std/eag": "text-and-data/eag",
  "std/heap": "data-structures/heap",
  "std/html": "text-and-data/html",
  "std/http": "io-and-system/network",
  "std/logger": "io-and-system/logger",
  "std/mime": "text-and-data/mime",
  "std/option_parser": "io-and-system/option-parser",
  "std/queue": "data-structures/queue",
  "std/regex": "text-and-data/regex",
  "std/supervisor": "concurrency/supervisor",
  "std/toml": "text-and-data/toml",
  "std/uri": "text-and-data/uri",
}

## What one name of an import binds: the module (a path of the folder, as in `Source.path`, or a `std/` name such as
## `std/http`) and the exported name, "" when the name is the alias of the whole module.
struct Bound
  target: String
  name: String
end

## One module of the folder: its path from the folder with "/" and the `.agc` ending, what `agentica doc` knows of it,
## and the names its imports bind (`imports_of`).
struct Source
  path: String
  module: Model.Module
  imports: Map[String, Bound]
end

## The anchors of the headings of one page so far: how many headings took each anchor, and the anchor of each
## top-level export by its name.
struct Slugs
  taken: Map[String, Int]
  named: Map[String, String]
end

## One page to write, at `path` under the output folder, with its text.
struct Page
  path: String
  text: String
end

## The names that the imports of `program`, the module at `path`, bind. An import of another file is resolved from the
## folder of `path`; one that leaves the folder, and a `pkg/` import, bind nothing.
def imports_of(path: String, program: Ast.Program) -> Map[String, Bound]
  bound: Map[String, Bound] = {}
  for decl in Declarations.imports_of(program.declarations)
    target = import_target(path, decl.path)
    next if target == ""

    case decl.alias
      some(alias) -> bound = bound.put(alias, Bound(target: target, name: ""))
      none -> bound = bound
    end

    for listed in decl.names
      bound = bound.put(listed.local, Bound(target: target, name: listed.name))
    end
  end

  bound
end

## The pages of `sources`: one for each, at its path with `.md` for `.agc`, and `index.md`. `readme` is the text of the
## README of the folder. `back` is the path from the output folder to the folder of the sources ("../" when the output
## is a folder inside it), so a page can link to a source line.
def pages(sources: List[Source], readme: Optional[String], back: String) -> List[Page]
  known: Map[String, Map[String, String]] = {}
  for source in sources
    known = known.put(source.path, anchors_of(source.path, source.module))
  end

  written = sources.map do |source: Source|
    Page(path: page_path(source.path), text: page_text(source, known, back))
  end

  written.push(Page(path: INDEX, text: index_text(sources, readme)))
end

## The path from the folder `from` to the folder `to`, both absolute, ending with "/" ("" for the same folder).
def relative(from: String, to: String) -> String
  here = Paths.path_parts(from)
  there = Paths.path_parts(to)
  common = 0
  while common < here.size and common < there.size and here[common] == there[common]
    common += 1
  end

  ups = here.drop(common).map do |_: String| ".." end
  parts = ups.concat(there.drop(common))
  return "" if parts.size == 0

  "#{parts.join("/")}/"
end

private

## The page of the index. A module `index.agc` at the top of the folder would have it (app/cli_doc.agc refuses one).
INDEX = "index.md"
SOURCE_END = ".agc"
PAGE_END = ".md"

# The module an import names: a std/ module with a page, or a path of the folder; "" for anything else.
def import_target(path: String, written: String) -> String
  return written if STD_PAGES.has_key?(written)
  return "" if written.start_with?("std/") or written.start_with?("pkg/") or written.start_with?("/")

  folder = Paths.directory_of(path)
  joined = written
  if folder != ""
    joined = Paths.join(folder, written)
  end

  return "" if leaves?(joined)

  "#{Paths.folded(joined)}#{SOURCE_END}"
end

# Whether a path climbs above the folder of the sources: a ".." part with no part left to remove.
def leaves?(path: String) -> Bool
  depth = 0
  for part in Paths.path_parts(path)
    if part == ".."
      depth -= 1
      return true if depth < 0
    elsif part != "."
      depth += 1
    end
  end

  false
end

def page_path(path: String) -> String = "#{stem(path)}#{PAGE_END}"

def stem(path: String) -> String = path.slice(0, path.length - SOURCE_END.length)

# The path from the page of `path` back to the output folder.
def up_from(path: String) -> String = "../" * (Paths.path_parts(path).size - 1)

def page_text(source: Source, known: Map[String, Map[String, String]], back: String) -> String
  blocks = ["# #{title_of(source.path)}"]
  case source.module.doc
    some(doc) -> blocks = blocks.push(doc)
    none -> blocks = blocks
  end

  up = up_from(source.path)
  for item in source.module.items
    blocks = blocks.concat(item_blocks(source, known, item, "##", "#{up}#{back}#{source.path}"))
  end

  "#{blocks.join("\n\n")}\n"
end

def title_of(path: String) -> String = "Module `#{stem(path)}`"

# The anchor of each top-level export of the page of `path`, as GitHub and Hugo give them: the title first, then each
# export and the exports of its module blocks in the order of the page, and a heading whose anchor was taken before
# gets `-1`, `-2` and so on.
def anchors_of(path: String, documented: Model.Module) -> Map[String, String]
  slugs = doc_slugs(with_slug(Slugs(taken: {}, named: {}), title_of(path), ""), documented.doc)
  for item in documented.items
    slugs = item_slugs(slugs, item, item.name)
  end

  slugs.named
end

# The headings that a doc writes take anchors too: each line that starts with one to six `#` and a space, outside a
# fenced code block.
def doc_slugs(slugs: Slugs, doc: Optional[String]) -> Slugs
  out = slugs
  fenced = false
  for line in doc.unwrap_or("").split("\n")
    if line.start_with?("```") or line.start_with?("~~~")
      fenced = !fenced
    elsif !fenced
      text = heading_text(line)
      if text.some?
        out = with_slug(out, text.unwrap!, "")
      end
    end
  end

  out
end

def heading_text(line: String) -> Optional[String]
  marks = 0
  while marks < line.length and marks < 7 and line.at(marks) == "#"
    marks += 1
  end

  return none if marks == 0 or marks > 6 or marks >= line.length or line.at(marks) != " "

  some(line.slice(marks + 1, line.length - marks - 1).strip)
end

def item_slugs(slugs: Slugs, item: Model.Item, named: String) -> Slugs
  out = doc_slugs(with_slug(slugs, item.name, named), item.doc)
  case item.detail
    Model.Detail.Module(inner) ->
      for nested in inner
        out = item_slugs(out, nested, "")
      end

    _ -> out = out
  end

  out
end

def with_slug(slugs: Slugs, heading: String, name: String) -> Slugs
  base = slug(heading)
  count = slugs.taken.get(base).unwrap_or(0)
  anchor = base
  if count > 0
    anchor = "#{base}-#{count}"
  end

  named = slugs.named
  if name != "" and !named.has_key?(name)
    named = named.put(name, anchor)
  end

  Slugs(taken: slugs.taken.put(base, count + 1), named: named)
end

# A heading as an anchor: lowercase, a space as `-`, and only letters, digits, `_` and `-` kept.
def slug(heading: String) -> String
  kept = heading.downcase.split("").map do |char: String| slug_char(char) end
  kept.join("")
end

def slug_char(char: String) -> String
  return "-" if char == " "
  return char if char == "-" or name_char?(char)

  ""
end

def item_blocks(
  source: Source,
  known: Map[String, Map[String, String]],
  item: Model.Item,
  level: String,
  file: String,
) -> List[String]
  blocks = ["#{level} #{item.name}", "```agentica\n#{item.signature}\n```"]
  case item.doc
    some(doc) -> blocks = blocks.push(doc)
    none -> blocks = blocks
  end

  parts = DocText.part_lines(item)
  if parts.size > 0
    blocks = blocks.push(parts.join("\n"))
  end

  linked = links(source, known, item)
  if linked.size > 0
    blocks = blocks.push("See: #{linked.join(", ")}")
  end

  blocks = blocks.push("[Source](#{destination("#{file}#L#{item.span.start.line}")})")
  case item.detail
    Model.Detail.Module(inner) ->
      for nested in inner
        blocks = blocks.concat(item_blocks(source, known, nested, "#{level}#", file))
      end

    _ -> blocks = blocks
  end

  blocks
end

# The links of the names that the signature, the fields and the variants of `item` write, in order and once each.
def links(source: Source, known: Map[String, Map[String, String]], item: Model.Item) -> List[String]
  found: List[String] = []
  for name in names_in(written_texts(item))
    next if name == item.name

    link = link_of(source, known, name)
    if link != "" and !found.include?(link)
      found = found.push(link)
    end
  end

  found
end

def written_texts(item: Model.Item) -> List[String]
  case item.detail
    Model.Detail.Struct(fields) -> [item.signature].concat(fields.map do |field: Model.Field| field.type end)
    Model.Detail.Enum(variants) ->
      [item.signature].concat(variants.map do |variant: Model.Variant| variant.payload.join(" ") end)
    _ -> [item.signature]
  end
end

# The names that start with a capital letter in `texts`, a dotted chain as one name (`Deep.Item`).
def names_in(texts: List[String]) -> List[String]
  names: List[String] = []
  for text in texts
    current = ""
    quoted = false
    for char in text.split("").push(" ")
      # A string literal of a default value names nothing.
      if char == "\""
        quoted = !quoted
        current = ""
        next
      end

      next if quoted

      if name_char?(char) or (char == "." and current != "")
        current += char
        next
      end

      if current != "" and capital?(current.at(0))
        names = names.push(without_dot(current))
      end

      current = ""
    end
  end

  names
end

def without_dot(name: String) -> String
  return name.slice(0, name.length - 1) if name.end_with?(".")

  name
end

def name_char?(char: String) -> Bool
  code = char.code
  char == "_" or capital?(char) or (code >= 97 and code <= 122) or (code >= 48 and code <= 57)
end

def capital?(char: String) -> Bool = char.code >= 65 and char.code <= 90

# The Markdown link of `name` as the module of `source` writes it, or "" when it names nothing this page can link.
def link_of(source: Source, known: Map[String, Map[String, String]], name: String) -> String
  parts = name.split(".")
  if parts.size == 1
    own = known[source.path].get(name)
    return "[`#{name}`](##{own.unwrap!})" if own.some?

    bound = source.imports.get(name)
    return "" if bound.none? or bound.unwrap!.name == ""

    return target_link(source, known, name, bound.unwrap!.target, bound.unwrap!.name)
  end

  bound = source.imports.get(parts[0])
  return "" if bound.none? or bound.unwrap!.name != "" or parts.size != 2

  target_link(source, known, name, bound.unwrap!.target, parts[1])
end

def target_link(
  source: Source,
  known: Map[String, Map[String, String]],
  shown: String,
  target: String,
  name: String,
) -> String
  return "[`#{shown}`](#{SITE_LIBRARY}#{STD_PAGES[target]}/)" if STD_PAGES.has_key?(target)

  found = known.get(target)
  return "" if found.none?

  anchor = found.unwrap!.get(name)
  return "" if anchor.none?

  "[`#{shown}`](#{destination("#{up_from(source.path)}#{page_path(target)}##{anchor.unwrap!}")})"
end

def index_text(sources: List[Source], readme: Optional[String]) -> String
  blocks: List[String] = []
  heading = "# Modules"
  case readme
    some(text) ->
      blocks = blocks.push(text.strip)
      heading = "## Modules"
    none -> blocks = blocks
  end

  lines = sources.map do |source: Source| module_line(source) end
  blocks = blocks.push(heading).push(lines.join("\n"))
  "#{blocks.join("\n\n")}\n"
end

# A link destination as CommonMark reads it: in angle brackets when the path has a space or a parenthesis.
def destination(path: String) -> String
  return "<#{path}>" if path.include?(" ") or path.include?("(") or path.include?(")")

  path
end

def module_line(source: Source) -> String
  link = "[#{stem(source.path)}](#{destination(page_path(source.path))})"
  case Model.summary(source.module.doc)
    some(summary) -> "- #{link}: #{summary}"
    none -> "- #{link}"
  end
end
