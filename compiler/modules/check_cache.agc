## The cache of checked modules of `agentica check` and `agentica type-at` (issue #630). A module that was checked once
## and did not change, with everything it imports, is not checked again, and its file is not lexed and parsed in full
## again either. The machine keeps one entry for each file of a program (io/check_cache.agc, `Workspace.CheckCache`);
## this file decides what an entry says and when it may be used, and does no I/O.
##
## An entry holds eight things about the text of one file: its SHA-256, the tree digest at which the file passed a
## check (`tree`), the digest at which it passed as a root (`root`), what it shows to its importers (`interface`,
## interface.agc), whether the text follows the style rule blank_line_after_end (`styled`), the stub, the files its
## imports name, and the type of each of its constants (type_code.agc). The tree digest is the SHA-256 of the text, of
## the shape of the file (what its project or package says of it and the files its imports name and reach,
## Modules.shape_of) and of the interface digests of the files it imports, so it changes when the file or the interface
## of anything under it changes, and not when a body under it does. A module whose tree digest is the one its entry
## vouches for, and whose constants the entry types, is `clean`: every function body and constant in it passed the
## check of that tree, and a new check of the same tree gives the same result, since a body is checked from the text of
## its module and the interfaces of what it imports and nothing else. The checker skips the bodies,
## constants and field defaults of the clean modules (`Checker.check_query_taking`) and reads the types of their
## constants from the entry. `styled` is a fact about the text alone, so it does not need the tree: a text that the
## entry says is styled is not lexed again for the style rule (check_style.agc); a text that breaks the rule is never
## marked, and is lexed and reported as always.
##
## An entry speaks for the bodies of its own file only: a file it imports may have a problem in a body, which a check
## of several files at once (analysis/check_group.agc) saw. That file has no entry for the tree, so a check finds it.
## `root` speaks for the whole program of the file: it is made of the tree digest and how the file is read
## (`root_digest`), and is kept only when the program had no problem. With `imports` and `interface`, the next run
## makes the tree digests from the texts and the entries, with no parse (analysis/check_proof.agc): a root passes when
## its digest is the same and each file it reaches is vouched for.
##
## The stub is the text of the file with every private function, but for the one-line ones, the statements of every
## other function body, and the value of every long constant that is more than one literal (`kept_value?`), blanked; a
## template stays whole, since its body is checked again for each instance that an importer which changed asks for, and
## so does a generic function that needs something of its type arguments (its JSON needs are read from its body,
## Checker.json_needs). It has the same length, line breaks and offsets, so every span of a declaration is the one the
## whole text gives, and it lexes and parses much faster than the text. A private function is left out because an
## importer cannot name it and the bodies of a clean module are not checked; one that a kept generic function calls
## stays. The loader parses the stub of a file whose text digest an entry holds, in place of the text
## (Modules.load_checked); the module is then `stubbed`, and is used only while it is `clean`, since its bodies are not
## there to be checked. A stub is made from a parse of the text and is kept only after it parses again with the same
## declarations (`stub_of`). An entry that cannot be decoded, or that is for another text, is a miss; nothing here
## halts or gives a different diagnostic because of what an entry holds.

import Diag from "../diagnostics/diagnostic"
import Ast from "../syntax/ast"
import Walk from "../syntax/ast_walk"
import Lexer from "../syntax/lexer"
import Parser from "../syntax/parser"
import Declarations from "declarations"
import Workspace from "workspace"

## A constant whose value is shorter than this keeps its value in the stub: it is cheap to read and to check.
ELIDE_FROM = 24

## What an entry says about the text whose digest was asked for: `tree` is "" when no check vouches for it, `root` is
## "" when it did not pass as a root, `interface` is what the text shows (Interface.of_text), `styled` is true when the
## text has no `end` that the style rule blank_line_after_end refuses (false when it has one, or nobody looked), `stub`
## is "" when the entry has none, `imports` lists the files that its imports name, as written
## (Modules.import_files), and `constants` holds the type of each constant of the file by its name, as type_code.agc
## writes it (all of them, or none).
struct Entry
  tree: String
  root: String
  interface: String
  styled: Bool
  stub: String
  imports: List[String]
  constants: Map[String, String]
end

## The SHA-256 of `text` as 64 lowercase hex digits.
def text_digest(text: String) -> String = OpenSSL.Digest.sha256_hexdigest(text.bytes)

## The tree digest of a file: `shape` (what describes it apart from its text), the digest of its text and the interface
## digests of the files it imports, in the order of its import lines.
def tree_digest(shape: String, digest: String, imported: List[String]) -> String
  pieces = [FORMAT, shape, digest].concat(imported)
  OpenSSL.Digest.sha256_hexdigest(pieces.map(&piece).join("").bytes)
end

## The digest at which a root passes: its tree digest and whether it is read as a test file, whose `test_*` functions
## have rules of their own. The rest of the settings does not change what `check` says of a tree that resolved, or is
## in the head of every entry (io/check_cache.agc: the binary, the environment, the manifests).
def root_digest(tested: Bool, tree: String) -> String = tree_digest("root #{tested}", tree, [])

## Every piece is written with its length, so two different lists never give one text.
def piece(text: String) -> String = "#{text.length}:#{text}"

## The names of the constants that `program` declares, sorted.
def constant_names(program: Ast.Program) -> List[String]
  names: List[String] = []
  for wrapped in program.declarations
    case Declarations.unwrap(wrapped)
      Ast.Decl.Constant(node) -> names = names.push(node.name)
      _ -> next
    end
  end

  names.sort
end

## The entry the cache holds for the file `key` if it is for the text with `digest`, else `none`.
def find(cache: Workspace.CheckCache, key: String, digest: String) -> Optional[Entry]
  return none if !cache.on

  raw = cache.read.call(key)
  return none if !raw.ok?

  decode(raw.unwrap!, digest)
end

## The entry the cache holds for the file `key`, whatever text it is for.
def last(cache: Workspace.CheckCache, key: String) -> Optional[Entry]
  return none if !cache.on

  raw = cache.read.call(key)
  start = "#{FORMAT}\ntext ".length
  return none if !raw.ok? or raw.unwrap!.length < start + DIGEST_CHARS

  decode(raw.unwrap!, raw.unwrap!.slice(start, DIGEST_CHARS))
end

## The text of an entry for the text with `digest`: seven lines of head, the stub, then one line for each import and
## one for each constant.
def encode(digest: String, entry: Entry) -> String
  imports = entry.imports.map do |file: String| "\n#{IMPORT_START}#{escaped(file)}" end
  constants = entry.constants.keys.sort.map do |name: String|
    "\n#{CONSTANT_WORD} #{name} #{escaped(entry.constants[name])}"
  end

  tail = imports.concat(constants).join("")
  head = [
    FORMAT,
    "text #{digest}",
    "tree #{written_digest(entry.tree)}",
    "root #{written_digest(entry.root)}",
    "face #{entry.interface}",
    "style #{styled_digit(entry.styled)}",
    "stub #{entry.stub.length} #{text_digest(entry.stub)} #{text_digest(tail)}",
  ].join("\n")

  head + "\n" + entry.stub + tail
end

## Keeps the entry of the file `key` for the text with `digest`. False when the machine could not.
def store(cache: Workspace.CheckCache, key: String, digest: String, entry: Entry) -> Bool
  return false if !cache.on

  cache.write.call(key, encode(digest, entry))
end

## The stub of `text`, which `program` is the parse of, or `none` when there is none worth keeping: nothing to blank,
## a module block in the file, or the text does not have the shape the cut relies on, or the stub does not parse to the
## same declarations.
def stub_of(text: String, program: Ast.Program, kept: Set[String]) -> Optional[String]
  # A module block of the file is checked with the file's private functions, which a stub leaves out.
  return none if Declarations.modules_of(program.declarations).size > 0

  whole = with_callees(program.declarations, kept.union(one_line_generics(program.declarations)))
  cuts = cuts_of(text, program.declarations, whole)
  return none if !cuts.ok? or cuts.unwrap!.size == 0

  pieces: List[String] = []
  at = 0
  for cut in cuts.unwrap!
    pieces = pieces.push(text.slice(at, cut.first - at))
    pieces = pieces.push(replacement(text.slice(cut.first, cut.stop - cut.first), cut.wrap))
    at = cut.stop
  end

  stub = pieces.push(text.slice(at, text.length - at)).join("")
  return some(stub) if stub.length == text.length and same_declarations?(program, stub, whole)

  none
end

## The kept functions and every function of the file that one of them calls or names, to a fixed point: a template is
## checked again for each new instance, or read for its needs, with the private functions it uses.
def with_callees(declarations: List[Ast.Decl], kept: Set[String]) -> Set[String]
  return kept if kept.size == 0

  bodies: Map[String, List[Ast.Stmt]] = {}
  for wrapped in declarations
    case Declarations.unwrap(wrapped)
      Ast.Decl.Function(node) -> bodies = bodies.put(node.name, node.body)
      _ -> next
    end
  end

  found = kept
  work = kept.to_a
  while !work.empty?
    name = work[work.size - 1]
    work = work.take(work.size - 1)
    nodes = bodies.get(name, []).map do |stmt: Ast.Stmt| Walk.Node.Stmt(stmt) end
    at = 0
    while at < nodes.size
      named = case nodes[at]
        Walk.Node.Expr(Ast.Expr.Call(call)) -> call.name
        Walk.Node.Expr(Ast.Expr.FunctionRef(ref)) -> ref.name
        _ -> ""
      end

      if bodies.has_key?(named) and !found.include?(named)
        found = found.add(named)
        work = work.push(named)
      end

      nodes = nodes.concat(Walk.children(nodes[at]))
      at += 1
    end
  end

  found
end

## Whether the stub can leave out the whole of a function: a private one, which the importers of its file cannot name
## and whose body a clean module does not check. An extern one stays, and so does one with a doc or an attribute, so
## that the doc or `@Derivation(...)` stays on the declaration it is for.
def droppable?(wrapped: Ast.Decl, node: Ast.FunctionDecl) -> Bool
  return false if Declarations.exported?(wrapped) or !node.attributes.empty?

  case node.native
    some(_) -> false
    none -> node.doc.none?
  end
end

private

# The first line of an entry and of every tree digest; change it when the meaning of an entry changes.
FORMAT = "agentica-check-8"

# The digest of a tree and of a text is 64 hex digits; an entry without a vouched tree holds this in its place.
DIGEST_CHARS = 64
NO_TREE = "0000000000000000000000000000000000000000000000000000000000000000"

# `end` closes a function; the stub keeps it and the line break before it.
END_WORD = "end"

# What stands before the root digest and before the interface digest in an entry.
ROOT_LINE = "\nroot "
FACE_LINE = "\nface "

# What follows the interface digest in an entry: the style line and the start of the stub line, which are as long
# as each other.
STYLED_STUB = "\nstyle 1\nstub "
UNSTYLED_STUB = "\nstyle 0\nstub "

# The digits of the length of the stub in an entry, at most.
SIZE_DIGITS = 12

# The longest line of the head that holds the length of the stub, its digest and that of the lines after it.
STUB_LINE_CHARS = 12 + 1 + 64 + 1 + 64

# The start of the line of an import in the tail of an entry.
IMPORT_START = "import "

# The line of a constant in the tail of an entry: this word, the name and the type, with one space between.
CONSTANT_WORD = "const"

# Blanks for the stub, in pieces of this many.
BLANK_RUN = 128
BLANKS = (
  "                                                                " +
  "                                                                "
)

# A piece of the text to blank, from its first character to the one before `stop`; `wrap` makes it a parenthesized
# zero (a constant's value) instead of blanks (the statements of a body).
struct Cut
  first: Int
  stop: Int
  wrap: Bool
end

# The entry in `raw` if it is well formed and for `digest`. Every length is looked at before a slice is taken: an entry
# is the content of a file that anyone who can write the folder may have changed.
def decode(raw: String, digest: String) -> Optional[Entry]
  head = "#{FORMAT}\ntext #{digest}\ntree "
  room = head.length + 3 * DIGEST_CHARS + ROOT_LINE.length + FACE_LINE.length
  return none if !raw.start_with?(head) or raw.length < room + 1

  digests = raw.slice(head.length, room - head.length).replace(FACE_LINE, ROOT_LINE).split(ROOT_LINE)
  return none if digests.size != 3 or digests.any? do |found: String| found.length != DIGEST_CHARS end

  rest = raw.slice(room, raw.length - room)
  styled = rest.start_with?(STYLED_STUB)
  return none if !styled and !rest.start_with?(UNSTYLED_STUB)

  after = rest.slice(STYLED_STUB.length, rest.length - STYLED_STUB.length)
  at = after.index_of("\n")
  return none if at.none? or at.unwrap! > STUB_LINE_CHARS

  sizes = after.slice(0, at.unwrap!).split(" ")
  return none if sizes.size != 3 or sizes[0].length > SIZE_DIGITS

  size = sizes[0].to_i()
  start = at.unwrap! + 1
  return none if !size.ok? or size.unwrap! < 0 or start + size.unwrap! > after.length

  # A stub or a tail that is not the one whose digest the entry holds was damaged, and the entry is dropped.
  stub = after.slice(start, size.unwrap!)
  tail = after.slice(start + size.unwrap!, after.length - start - size.unwrap!)
  return none if text_digest(stub) != sizes[1] or text_digest(tail) != sizes[2]

  lines = tail.split("\n").drop(1)
  imports = lines.take_while do |line: String| line.start_with?(IMPORT_START) end
  constants = decode_constants(lines.drop(imports.size))
  return none if !constants.ok?

  some(
    Entry(
      tree: read_digest(digests[0]),
      root: read_digest(digests[1]),
      interface: digests[2],
      styled: styled,
      stub: stub,
      imports: imports.map do |line: String|
        unescaped(line.slice(IMPORT_START.length, line.length - IMPORT_START.length))
      end,
      constants: constants.unwrap!,
    ),
  )
end

# A digest of an entry that may be missing, "".
def written_digest(digest: String) -> String
  return NO_TREE if digest == ""

  digest
end

def read_digest(written: String) -> String
  return "" if written == NO_TREE

  written
end

# The constants of an entry, each in a `const NAME TYPE` line.
def decode_constants(lines: List[String]) -> Result[Map[String, String]]
  found: Map[String, String] = {}
  prefix = "#{CONSTANT_WORD} "
  for line in lines
    return error("a constant line of the entry is wrong") if !line.start_with?(prefix)

    # The name ends at the first space; the type is the rest, which may hold spaces (the key of a file).
    rest = line.slice(prefix.length, line.length - prefix.length)
    space = rest.index_of(" ")
    if space.none? or space.unwrap! == 0 or space.unwrap! + 1 >= rest.length
      return error("a constant line of the entry is wrong")
    end

    name = rest.slice(0, space.unwrap!)
    return error("a constant appears twice in the entry") if found.has_key?(name)

    found = found.put(name, unescaped(rest.slice(space.unwrap! + 1, rest.length - space.unwrap! - 1)))
  end

  ok(found)
end

def styled_digit(styled: Bool) -> String
  return "1" if styled

  "0"
end

# A type text on one line: the key of a file may hold a line feed.
def escaped(text: String) -> String = text.replace("%", "%25").replace("\n", "%0A")

def unescaped(text: String) -> String = text.replace("%0A", "\n").replace("%25", "%")

# The generic functions of one line, which stay in the stub, and whose bodies the check of an importer reads
# (Checker.json_needs, Templates.find). What they call stays too: without the function `f`, `x |> f()` is a
# method call.
def one_line_generics(declarations: List[Ast.Decl]) -> Set[String]
  names = declarations.flat_map do |wrapped: Ast.Decl|
    case Declarations.unwrap(wrapped)
      Ast.Decl.Function(node) if node.expression and node.type_parameters.size > 0 -> [node.name]
      _ -> []
    end
  end

  Set.new(names)
end

# The pieces of the text to blank: the statements of each function body, from the first statement up to the `end` that
# closes the function (the last statement, a heredoc included, ends before it), and the value of each long constant
# that is more than one literal. A one-line function (`def f() -> T = value`) has no `end` and little to blank, so it
# stays whole; nothing reads the body of one that is not generic. A declaration that the cut cannot be trusted for
# fails the stub.
def cuts_of(text: String, declarations: List[Ast.Decl], kept: Set[String]) -> Result[List[Cut]]
  cuts: List[Cut] = []
  floor = 0
  for wrapped in declarations
    found: List[Cut] = []
    case Declarations.unwrap(wrapped)
      Ast.Decl.Function(node) if node.expression or kept.include?(node.name) -> next
      Ast.Decl.Function(node) -> found = try function_cut(text, node, droppable?(wrapped, node))
      Ast.Decl.Constant(node) -> found = value_cut(node)
      _ -> next
    end

    for cut in found
      return error("the cuts overlap") if cut.first < floor or cut.stop > text.length

      cuts = cuts.push(cut)
      floor = cut.stop
    end
  end

  ok(cuts)
end

# The cut of a function: the statements of its body, or all of it when `whole`.
def function_cut(text: String, node: Ast.FunctionDecl, whole: Bool) -> Result[List[Cut]]
  return ok([]) if node.body.size == 0 and !whole

  first = node.span.start.offset
  last = first
  if node.body.size > 0
    last = Ast.stmt_span(node.body[node.body.size - 1]).stop.offset
    if !whole
      first = Ast.stmt_span(node.body[0]).start.offset
    end
  end

  stop = end_offset(text, last, node.span.stop.offset) - END_WORD.length
  if stop < last or stop + END_WORD.length > text.length or text.slice(stop, END_WORD.length) != END_WORD
    return error("the body of #{node.name} does not end where the stub needs it to")
  end

  if whole
    stop += END_WORD.length
  end

  ok([Cut(first: first, stop: stop, wrap: false)])
end

# The offset after the `end` that closes a function whose span stops at `stop`: the span goes on over the line break
# that follows the `end`, and over a comment on its line. `floor` is before the `end`.
def end_offset(text: String, floor: Int, stop: Int) -> Int
  return stop if stop > text.length

  at = trimmed(text, floor, stop)
  line = at
  while line > floor and text.slice(line - 1, 1) != "\n"
    line -= 1
  end

  mark = text.slice(line, at - line).index_of("#")
  return trimmed(text, floor, line + mark.unwrap!) if mark.some?

  at
end

# `stop` moved back over the blanks and line breaks before it, down to `floor`.
def trimmed(text: String, floor: Int, stop: Int) -> Int
  at = stop
  while at > floor and " \t\r\n".include?(text.slice(at - 1, 1))
    at -= 1
  end

  at
end

def value_cut(node: Ast.ConstDecl) -> List[Cut]
  span = Ast.expr_span(node.value)
  return [] if span.stop.offset - span.start.offset < ELIDE_FROM or kept_value?(node.value)

  [Cut(first: span.start.offset, stop: span.stop.offset, wrap: true)]
end

# A value that a default or a duration may name (check_defaults.agc, check_duration.agc) stays in the stub: a check of
# such a name reads the value, and a blanked one makes the front end check the whole text again (analysis/front.agc,
# stand_in?). These values are a single literal or name, so they cost little to lex.
def kept_value?(value: Ast.Expr) -> Bool
  case value
    Ast.Expr.Literal(_) -> true
    # An enum variant with no payload, until the names are bound.
    Ast.Expr.TypeName(_) -> true
    Ast.Expr.Unary(node) -> node.op == "minus" and literal?(node.operand)
    Ast.Expr.EnumConstructor(node) -> node.args.size == 0 and node.named.size == 0
    Ast.Expr.Construct(node) -> node.args.size == 0
    Ast.Expr.FieldAccess(node) -> node.name == "bytes" and literal?(node.target)
    Ast.Expr.MethodCall(node) -> node.name == "bytes" and node.args.size == 0 and literal?(node.target)
    _ -> false
  end
end

def literal?(value: Ast.Expr) -> Bool
  case value
    Ast.Expr.Literal(_) -> true
    _ -> false
  end
end

# `piece` of the text as the stub has it, with the same length and line breaks. The statements of a body become a
# comment on each line but the first and the last, which are blanks: the last so the `end` after it keeps its place,
# the first so the look-ahead of the lexer for a line that starts with a dot or `|>` (continuation_follows?) stops
# there and does not walk the comment lines. A comment costs the lexer a step for the whole line, where blanks cost it
# a few steps each.
# The value of a constant becomes a parenthesized zero over the same characters: `(` first, `)` last, a `0` on the
# first line that has room for it, blanks around it on that line and the comment lines between. A value that does not
# have the room for that is left as it is.
def replacement(piece: String, wrap: Bool) -> String
  lines = piece.split("\n")
  widths = lines.map do |line: String| line.length - carriage(line).length end
  last = lines.size - 1
  zero = -1
  if wrap
    zero = zero_line(widths)
    return piece if zero < 0
  end

  out: List[String] = []
  at = 0
  for line in lines
    out = out.push(cell(widths[at], at, last, wrap, zero) + carriage(line))
    at += 1
  end

  out.join("\n")
end

# "\r" for a line that ends with one, which stays where it is.
def carriage(line: String) -> String
  return "\r" if line.end_with?("\r")

  ""
end

# The line of a constant's value that holds the zero: the first with room for it beside the parenthesis the first and
# last line have, or -1.
def zero_line(widths: List[Int]) -> Int
  last = widths.size - 1
  if last == 0
    return 0 if widths[0] >= 3

    return -1
  end

  at = 0
  while at <= last
    room = 1
    if at == 0 or at == last
      room = 2
    end

    return at if widths[at] >= room

    at += 1
  end

  -1
end

# One line of a replacement, `width` characters long, the line `at` of lines 0 to `last`; `zero` is the line with the
# zero of a constant's value (-1 for the statements of a body).
def cell(width: Int, at: Int, last: Int, wrap: Bool, zero: Int) -> String
  if !wrap
    return blanks(width) if at == 0 or at == last

    return commented(width)
  elsif last == 0
    return "(0" + blanks(width - 3) + ")"
  end

  opening = ""
  closing = ""
  if at == 0
    opening = "("
  end

  if at == last
    closing = ")"
  end

  if at == zero
    return opening + "0" + blanks(width - opening.length - 1 - closing.length) + closing
  elsif at == 0 or at == last
    return opening + blanks(width - opening.length - closing.length) + closing
  end

  commented(width)
end

# A comment over `width` characters, or nothing for an empty line.
def commented(width: Int) -> String
  return "" if width == 0

  "#" + blanks(width - 1)
end

def blanks(count: Int) -> String
  out = ""
  left = count
  while left > BLANK_RUN
    out = out + BLANKS
    left -= BLANK_RUN
  end

  out + BLANKS.slice(0, left)
end

# Whether the stub parses, and to the same declarations as the text: the same names, and each declaration over the same
# characters, so the spans of the headers are those of the text.
def same_declarations?(program: Ast.Program, stub: String, whole: Set[String]) -> Bool
  case Lexer.lex(stub)
    Diag.Outcome.Failed(_) -> false
    Diag.Outcome.Done(tokens) ->
      case Parser.parse(tokens, 0)
        Diag.Outcome.Failed(_) -> false
        Diag.Outcome.Done(parsed) -> same_list?(kept_declarations(program.declarations, whole), parsed.declarations)
      end
  end
end

# The declarations that a stub keeps: all but the private functions it leaves out, which are not one-line ones or
# in `whole`.
def kept_declarations(declarations: List[Ast.Decl], whole: Set[String]) -> List[Ast.Decl]
  declarations.select do |wrapped: Ast.Decl| kept?(wrapped, whole) end
end

def kept?(wrapped: Ast.Decl, whole: Set[String]) -> Bool
  case wrapped
    Ast.Decl.Function(node) -> node.expression or whole.include?(node.name) or !droppable?(wrapped, node)
    _ -> true
  end
end

def same_list?(whole: List[Ast.Decl], stub: List[Ast.Decl]) -> Bool
  return false if whole.size != stub.size

  at = 0
  while at < whole.size
    here = Declarations.span_of(whole[at])
    there = Declarations.span_of(stub[at])
    if (
      Declarations.name_of(whole[at]) != Declarations.name_of(stub[at]) or
      here.start.offset != there.start.offset or
      here.stop.offset != there.stop.offset
    )
      return false
    end

    at += 1
  end

  true
end
