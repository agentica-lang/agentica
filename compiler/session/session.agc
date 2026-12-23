## The session of `agentica repl` on the front end's side: the declarations and the names that the entries so far made,
## and how each new entry becomes the program the child loads (repl_image.agc) and the request that runs it.
##
## Each entry is compiled from one virtual file, `file`, through the stages as they are: the current declarations of
## the session, those of the entry, and a function that runs the entry's statements and takes every name of the
## session as a parameter. The checker gives the type of each name (a first check), then the function gives the value
## to show and every name back in a struct (a second check), and that program is lowered and merged over the image.
## The lines of the file map to the lines of the session, which count every line typed, so a message points at what
## the user typed (`(repl):12:5`). A declaration is lexed once and parsed again only when its place in the file
## moves (`placed_pieces`); the front end takes the pieces parsed and parses only the lines written for the entry
## (`front_of`).

import Cache from "../analysis/cache"
import Front from "../analysis/front"
import Writer from "../bytecode/bytecode_writer"
import Builtins from "../catalog/builtins"
import Diag from "../diagnostics/diagnostic"
import Problems from "../diagnostics/problem"
import Lowering from "../lower/lowering"
import Declarations from "../modules/declarations"
import Paths from "../modules/import_path"
import Env from "../modules/link_env"
import Linker from "../modules/linker"
import Modules from "../modules/modules"
import Overlay from "../modules/overlay"
import TypeAt from "../query/type_at"
import Ast from "../syntax/ast"
import Lexer from "../syntax/lexer"
import Parser from "../syntax/parser"
import Source from "../syntax/source"
import SourceFile from "../syntax/source_file"
import Tokens from "../syntax/token"
import T from "../syntax/types"
import Image from "session_image"

## A name of the session: its type as the session's file writes it, the slot of the child that holds its value, the
## structs and enums its type names, and their entries in the image when it was bound (Image.entries). A name bound
## with a type keeps the text of it, which may name an alias: `stands` is the type it stood for ("" for another name).
struct Binding
  name: String
  type: String
  slot: Int
  types: List[String] = []
  entries: Map[String, Int] = {}
  stands: String = ""
end

## The parse of a piece at its place in the file of an entry: the offset and line it starts at, its declarations, where
## its first token starts, and the id after its nodes.
struct Placed
  offset: Int
  line: Int
  declarations: List[Ast.Decl]
  start: Source.Position
  next_id: Int
end

## A declaration of the session: the name it declares ("" for an import), its text, its first line and its rank in a
## file: imports, constants, types, then functions. key is what an import imports: the same file under the same names
## is one import, however its path is written. `tokens` are those of its text lexed once, from offset 0 and line 1,
## `chars`, `count` and `lines` the characters, the number of lines and the lines of its text (0 lines before it is
## lexed), `words` the lexemes of its tokens, `template` whether it has a template (`<<~EAG`), `first_id` the first id
## of its nodes (-1 before its first parse) and `placed` its last parse, which serves while it stays at that place.
struct Piece
  name: String
  text: String
  line: Int
  rank: Int = 3
  key: String = ""
  tokens: List[Tokens.Token] = []
  chars: Int = 0
  count: Int = 0
  lines: List[String] = []
  words: Map[String, Bool] = {}
  template: Bool = false
  first_id: Int = -1
  placed: Optional[Placed] = none
end

## The lines of the session that `:load` entered from the file `file` (as typed), from line `first` on.
struct Load
  file: String
  first: Int
  count: Int
end

## The session. `file` is the path of its virtual file, `text` every line typed so far, `lines` their number, `slots`
## the number of slots of the child in use, `image` what the child holds, `loads` the lines that files entered,
## `folder` the folder that the relative imports of the entry being compiled resolve from ("" for the session's),
## `next_id` the first node id that no piece holds, and `defaults` the builtin enums of Builtins.default_enums.
struct Session
  file: String
  pieces: List[Piece]
  bindings: Map[String, Binding]
  text: String
  lines: Int
  entries: Int
  slots: Int
  image: Image.Image
  defaults: Set[String]
  loads: List[Load] = []
  folder: String = ""
  next_id: Int = 0
end

## The first program of a session, which serves the entries, and the session that has only it.
enum Started
  Ready(Session, Bytes)
  Failed(Problems.Problem)
end

## What the child is sent for an entry: the program (empty when the child has it already), the number of the entry
## function, the slots it reads and writes, the type of the value it shows ("" for none), the names it binds anew or
## with a new type, the names it declares, the names whose struct or enum it declared again, which the session drops,
## and the names it binds that the session cannot keep, as its file cannot write their type. `ran` is the
## session after the entry, and `loaded` the one after a failure of it, when the child has the program but not the
## declarations and names of the entry.
struct Request
  bytes: Bytes
  entry: Int
  reads: List[Int]
  writes: List[Int]
  shown: String
  bound: List[Binding]
  declared: List[String]
  dropped: List[String]
  skipped: List[String]
  ran: Session
  loaded: Session
end

## An entry compiled: the request, an entry that needs more lines, or the first problem.
enum Compiled
  Run(Request)
  Incomplete
  Failed(Problems.Problem)
end

## The type of an expression (`:type`), an expression that needs more lines, or the first problem.
enum Typed
  Type(String)
  Incomplete
  Failed(Problems.Problem)
end

## Whether a problem's file is the session's virtual file, which a problem names by its whole path.
def session_file?(session: Session, file: String) -> Bool = file == session.file or file.end_with?("/#{session.file}")

## Starts a session in the virtual file `file`, whose folder is the base of its imports. The first program is in a
## file of its own, so the lines of its spans never meet those of the session's text.
def start(file: String, settings: Env.Settings) -> Started
  base = "#{file} serve"
  checked = Front.query_file(base, over(settings, base, SERVE))
  case checked
    Front.Outcome.Rejected(problem) -> Started.Failed(problem)
    Front.Outcome.Done(front) ->
      case Lowering.lower(front.linked, front.checked)
        Lowering.Lowered.Failed(problem) -> Started.Failed(problem)
        Lowering.Lowered.Done(program) ->
          over = Writer.write_over(program, settings.version, Writer.no_tables())
          case over.written
            Writer.Written.Failed(problem) -> Started.Failed(problem)
            Writer.Written.Done(bytes) ->
              image = Image.first(program, over.tables)
              Started.Ready(
                Session(
                  file: file,
                  pieces: [],
                  bindings: {},
                  text: "",
                  lines: 0,
                  entries: 0,
                  slots: 0,
                  image: image,
                  defaults: Builtins.default_enums(),
                ),
                bytes,
              )
          end
      end
  end
end

## The session with the lines of an entry that did not run, so the lines of the next one count after them.
def typed(session: Session, text: String) -> Session
  session.with(text: session.text + text + "\n", lines: session.lines + text.split("\n").size, folder: "")
end

## Compiles the text of the file `file` as one entry: its `private` line is left out, its relative imports resolve
## from `folder` (the file's folder, from the working folder), and a problem in its lines names the file.
def load(session: Session, file: String, folder: String, text: String, settings: Env.Settings) -> Compiled
  lines = public_text(text).split("\n")
  load = Load(file: file, first: session.lines + 1, count: lines.size)
  compile(session.with(loads: session.loads.push(load), folder: folder), lines.join("\n"), settings)
end

## Compiles an entry, whose first line is the one after the session's.
def compile(session: Session, text: String, settings: Env.Settings) -> Compiled
  case items_of(session, text)
    Items.Incomplete -> Compiled.Incomplete
    Items.Failed(problem) -> Compiled.Failed(problem)
    Items.Found(items) -> compile_items(session, text, items, settings)
  end
end

## The type of the expression `text` in the session, which runs nothing.
def type_of(session: Session, text: String, settings: Env.Settings) -> Typed
  case items_of(session, text)
    Items.Incomplete -> Typed.Incomplete
    Items.Failed(problem) -> Typed.Failed(problem)
    Items.Found(items) ->
      plan = planned(session, text, items, [], session.entries + 1)
      case first_check(session, plan, settings)
        Checks.Failed(problem) ->
          moved = moved_names(session, plan, settings)
          return Typed.Failed(problem) if moved.size == 0

          type_of(without(session, moved), text, settings)
        Checks.Done(found) ->
          return type_of(without(session, found.moved), text, settings) if found.moved.size > 0

          return Typed.Failed(not_expression(session, text)) if !plan.shows

          Typed.Type(found.shown)
      end
  end
end

private

# The ids handed out beyond twice those that the pieces hold, before every piece is numbered again from 0.
ID_SLACK = 4096
# The base of every session: main serves the entries.
SERVE = "def main() -> Void\n  FrontEnd.serve_session()\nend\n"
# The problems of the lexer that the next lines may close: a delimiter or a heredoc still open at the end.
OPEN_CODES = ["LEX-UNCLOSED-DELIMITER", "LEX-UNTERMINATED-HEREDOC"]
# The tokens of an attribute after its `@` on its line, so an entry that ends in one waits for its struct or def.
ATTRIBUTE_KINDS = Set.new(["type-name", "left-paren", "name", "dot", "comma", "right-paren"])
# The field of the value the entry shows, and the start of the names of the function and the struct of an entry.
SHOWN = "repl_shown_"
ENTRY = "repl_entry_"
RECORD = "ReplEntry"
NO_RETURN = "an entry gives the value of its last expression, and `return` cannot leave it"
RESERVED = [SHOWN, ENTRY, RECORD]
BLANKS = Set.new([" ", "\t", "\n", "\r"])

# The items of an entry, or an entry that needs more lines.
enum Items
  Found(List[Parser.EntryItem])
  Incomplete
  Failed(Problems.Problem)
end

# The plan of an entry's file: the declarations kept and added, the statements, the parameters, which names a struct,
# enum or alias of the entry drops, and whether its last item is an expression whose value it shows. `next_id` is the
# first id after those of the pieces, `placed` whether every piece is parsed at its place (`placed_pieces`), and
# `returns` where the value of each `return` of the entry itself starts, as `line:column` of the session.
struct Plan
  number: Int
  pieces: List[Piece]
  statements: List[Piece]
  params: List[Binding]
  held: Map[String, Binding]
  declared: List[String]
  dropped: List[String]
  shows: Bool
  next_id: Int
  placed: Bool
  returns: Set[String]
end

# The pieces of a plan placed in the file, the first id after theirs, and whether every one of them parsed alone.
struct Layout
  pieces: List[Piece]
  next_id: Int
  ok: Bool
end

# A heredoc opener `<<~NAME`: where it starts and its name.
struct Opener
  offset: Int
  name: String
end

# What the first check found: the type of the shown value ("" for none or Void), the names the entry binds, those it
# cannot keep, and the names of the session whose written type stands for another one now. `inspected` is true when the
# file does not reach the type of the shown value, which is then shown by its text.
struct Found
  shown: String
  bindings: List[Binding]
  skipped: List[String] = []
  moved: List[String] = []
  inspected: Bool = false
end

enum Checks
  Done(Found)
  Failed(Problems.Problem)
end

# One compile of an entry: what it gives, the names of the session that hold values of a type declared again, or the
# first problem.
enum Attempt
  Done(Compiled)
  Stale(List[String])
  Refused(Problems.Problem)
end

# The text of a file and the line of the session that each of its lines comes from.
struct Gen
  lines: List[String]
  origins: List[Int]
end

def without(session: Session, names: List[String]) -> Session
  session.with(bindings: session.bindings.filter do |name: String, _: Binding| !names.include?(name) end)
end

def over(settings: Env.Settings, file: String, text: String) -> Env.Settings
  buffer = Overlay.buffer(settings.workspace, settings.env.windows, file, SourceFile.Read.Text(text))
  settings.with(workspace: Overlay.over(settings.workspace, [buffer]), unused: false)
end

# The items of an entry, or an entry that needs more lines: a problem past its last character that is not blank, a
# delimiter or heredoc still open, or a doc comment with nothing after it.
def items_of(session: Session, text: String) -> Items
  end_at = content_end(text)
  case Lexer.lex(text)
    Diag.Outcome.Failed(found) ->
      return Items.Incomplete if found.span.start.offset >= end_at or OPEN_CODES.include?(found.code)

      Items.Failed(entry_problem(session, found.code, found.message, found.span, found.help))
    Diag.Outcome.Done(tokens) ->
      kinds = tokens.map { |token: Tokens.Token| token.kind }.filter { |kind: String| kind != "NL" and kind != "EOF" }
      return Items.Incomplete if kinds.size > 0 and kinds[kinds.size - 1] == "DOC"
      return Items.Incomplete if attribute_last?(tokens)

      reserved = tokens.filter { |token: Tokens.Token| reserved?(token) }
      if reserved.size > 0
        message = "#{reserved[0].lexeme} is a name that the session keeps for itself"
        return Items.Failed(entry_problem(session, "REPL-RESERVED-NAME", message, reserved[0].span, Diag.Help.NoHelp))
      end

      case Parser.parse_entry(tokens, 0)
        Diag.Outcome.Failed(found) ->
          return Items.Incomplete if found.span.start.offset >= end_at

          Items.Failed(entry_problem(session, found.code, found.message, found.span, found.help))
        Diag.Outcome.Done(items) ->
          openers = openers_by_line(tokens, text)
          lines = text.split("\n")
          Items.Found(items.map { |item: Parser.EntryItem| with_bodies(item, openers, lines) })
      end
  end
end

# True when the entry ends in an attribute, which the struct or def on a later line completes: its last line is an `@`
# at the start of the line, a type name and a closed `(...)` of names (`Alias.name` too). `puts(@name)` or `@count` is
# a problem at once.
def attribute_last?(tokens: List[Tokens.Token]) -> Bool
  kinds = tokens.map { |token: Tokens.Token| token.kind }
  last = kinds.size - 1
  while last >= 0 and (kinds[last] == "NL" or kinds[last] == "EOF")
    last -= 1
  end

  return false if last < 3 or kinds[last] != "right-paren"

  at = last - 1
  while at >= 0 and ATTRIBUTE_KINDS.include?(kinds[at])
    at -= 1
  end

  line_start = at == 0 or (at > 0 and kinds[at - 1] == "NL")
  at >= 0 and kinds[at] == "at" and line_start and kinds[at + 1] == "type-name" and kinds[at + 2] == "left-paren"
end

# The heredoc openers of the text by line, each once (the string tokens of a heredoc all stand where its opener does).
def openers_by_line(tokens: List[Tokens.Token], text: String) -> Map[Int, List[Opener]]
  found: Map[Int, List[Opener]] = {}
  last = -1
  for token in tokens
    at = token.span.start
    if at.offset != last and at.offset + 3 <= text.length and text.slice(at.offset, 3) == "<<~"
      opener = Opener(offset: at.offset, name: text.slice(at.offset + 3, token.span.stop.offset - at.offset - 3))
      found = found.put(at.line, found.get(at.line, []).push(opener))
      last = at.offset
    end
  end

  found
end

# The item with the bodies of the heredocs opened on its last line, which its span leaves out: the tokens of a heredoc
# stand where its opener stands, and its lines follow the line, each body after the one before (`lines` is the text
# split into lines).
def with_bodies(item: Parser.EntryItem, openers: Map[Int, List[Opener]], lines: List[String]) -> Parser.EntryItem
  stop = item.span.stop
  mine = openers.get(stop.line, [])
    .filter do |opener: Opener| opener.offset >= item.span.start.offset and opener.offset < stop.offset end

  return item if mine.size == 0

  last = stop.line
  for opener in mine
    while last < lines.size and !end_line?(lines[last], opener.name)
      last += 1
    end

    last += 1
  end

  ending = Source.Position(offset: stop.offset, line: last, column: 1)
  item.with(span: item.span.with(stop: ending))
end

# Whether a line ends the heredoc `name`, as the lexer takes it: spaces, then the name, then the end of the line.
def end_line?(line: String, name: String) -> Bool
  bare = line
  if bare.end_with?("\r")
    bare = bare.slice(0, bare.length - 1)
  end

  at = 0
  while at < bare.length and bare.slice(at, 1) == " "
    at += 1
  end

  bare.length - at == name.length and bare.slice(at, name.length) == name
end

# The offset after the last character of `text` that is not blank.
def content_end(text: String) -> Int
  at = text.length
  while at > 0 and BLANKS.include?(text.slice(at - 1, 1))
    at -= 1
  end

  at
end

# The names of the code that the session writes around an entry, which an entry cannot use.
def reserved?(token: Tokens.Token) -> Bool
  return false if token.kind != "name" and token.kind != "type-name"

  RESERVED.any? { |prefix: String| token.lexeme.start_with?(prefix) }
end

# The text with its `private` line blank: the line that holds the name `private` alone, as the parser takes it.
def public_text(text: String) -> String
  case Lexer.lex(text)
    Diag.Outcome.Failed(_) -> text
    Diag.Outcome.Done(tokens) ->
      lines = text.split("\n")
      at = 0
      for token in tokens
        before = at == 0 or tokens[at - 1].kind == "NL"
        after = at + 1 >= tokens.size or tokens[at + 1].kind == "NL" or tokens[at + 1].kind == "EOF"
        if token.kind == "name" and token.lexeme == "private" and before and after
          lines = lines.set(token.span.start.line - 1, "")
        end

        at += 1
      end

      lines.join("\n")
  end
end

# A problem of the entry's own text, whose lines start after the session's.
def entry_problem(
  session: Session,
  code: String,
  message: String,
  span: Source.Span,
  help: Diag.Help,
) -> Problems.Problem
  moved_problem(session, Problems.problem(session.file, "", code, message, span, help))
end

# An entry is compiled with every name of the session first. A name whose type was declared again holds values of the
# old type: the image tells which (`Attempt.Stale`), and the entry is compiled again without them. An entry that
# declares a type and does not check may fail only for such a name (`p.y` of a P that gained y): its declarations
# alone tell which names hold an old type (`stale_names`), and without any the first problem stands.
def compile_items(session: Session, text: String, items: List[Parser.EntryItem], settings: Env.Settings) -> Compiled
  dropped: List[String] = []
  tries = 0
  # Each try drops at least one more name.
  while tries <= session.bindings.size
    tries += 1
    case attempt(session, text, items, dropped, settings)
      Attempt.Done(compiled) -> return compiled
      Attempt.Stale(names) -> dropped = dropped.concat(names)
      Attempt.Refused(problem) ->
        stale = stale_names(session, text, items, dropped, settings)
        return Compiled.Failed(problem) if stale.size == 0

        dropped = dropped.concat(stale)
    end
  end

  Compiled.Failed(session_problem(session, "REPL-INTERNAL", "an entry did not settle its names"))
end

# Whether two spans of the session stand at the same lines and columns (offsets count the code the session writes).
def same_place?(a: Source.Span, b: Source.Span) -> Bool
  starts = a.start.line == b.start.line and a.start.column == b.start.column
  starts and a.stop.line == b.stop.line and a.stop.column == b.stop.column
end

# The names that hold a type the entry's declarations change: the declarations are compiled alone, without the names
# whose types are structs or enums, and a name is stale when the entries of its types are not the current ones after
# that. None when the entry declares no type or its declarations do not compile.
def stale_names(
  session: Session,
  text: String,
  items: List[Parser.EntryItem],
  dropped: List[String],
  settings: Env.Settings,
) -> List[String]
  return [] if items.flat_map(&type_declared).size == 0

  typed = session.bindings.values.filter do |binding: Binding|
    !dropped.include?(binding.name) and binding.entries.size > 0
  end

  return [] if typed.size == 0

  declarations = items.filter { |item: Parser.EntryItem| item.declaration.some? }
  aside = dropped.concat(typed.map { |binding: Binding| binding.name })
  case attempt(session, text, declarations, aside, settings)
    Attempt.Done(compiled) ->
      case compiled
        Compiled.Run(request) ->
          typed.filter { |binding: Binding| !current?(binding, request.ran.image) }
            .map do |binding: Binding| binding.name end

        _ -> []
      end

    Attempt.Stale(names) -> names
    Attempt.Refused(_) -> []
  end
end

def attempt(
  session: Session,
  text: String,
  items: List[Parser.EntryItem],
  dropped: List[String],
  settings: Env.Settings,
) -> Attempt
  plan = planned(session, text, items, dropped, session.entries + 1)
  # An entry of declarations alone binds no name and shows no value, which is all the first check finds: the second
  # check, which checks the same declarations, serves alone. When it refuses, the first check tells which problem the
  # entry has (the record of the second can fail first, on a type the entry took from a name). A name with a written
  # type needs the first check, which tells whether the type is still the same.
  if plan.statements.size == 0 and plan.params.all? { |binding: Binding| binding.stands == "" }
    outcome = second(session, text, plan, Found(shown: "", bindings: plan.params), settings)
    case outcome
      Attempt.Refused(_) ->
        case first_check(session, plan, settings)
          Checks.Failed(problem) -> return Attempt.Refused(suggested(session, plan, problem, settings))
          Checks.Done(_) -> return outcome
        end

      _ -> return outcome
    end
  end

  case first_check(session, plan, settings)
    Checks.Failed(problem) ->
      moved = moved_names(session, plan, settings)
      return Attempt.Stale(moved) if moved.size > 0

      Attempt.Refused(suggested(session, plan, problem, settings))
    Checks.Done(found) ->
      return Attempt.Stale(found.moved) if found.moved.size > 0

      second(session, text, plan, found, settings)
  end
end

# The names of a plan that does not check whose written type stands for another type now, or for none. The entry may
# fail only for them. One check answers for every name, unless a type stands for none: then the types are looked for by
# halves, each once however many names have it.
def moved_names(session: Session, plan: Plan, settings: Env.Settings) -> List[String]
  by_type: Map[String, List[Binding]] = {}
  for binding in plan.params
    if binding.stands != ""
      key = "#{binding.type} #{binding.stands}"
      by_type = by_type.put(key, by_type.get(key, []).push(binding))
    end
  end

  return [] if by_type.size == 0

  bare = plan.with(statements: [], params: [], shows: false)
  first = by_type.values.map { |same: List[Binding]| same[0] }
  moved: List[String] = []
  case first_check(session, bare.with(params: first), settings)
    Checks.Done(found) -> moved = found.moved
    Checks.Failed(_) ->
      case first_check(session, bare, settings)
        Checks.Failed(_) -> return []
        Checks.Done(_) -> moved = moved_by_halves(session, bare, first, settings)
      end
  end

  by_type.values
    .filter { |same: List[Binding]| moved.include?(same[0].name) }
    .flat_map { |same: List[Binding]| same.map { |binding: Binding| binding.name } }
end

# The moved names of `held`, which do not check together.
def moved_by_halves(session: Session, bare: Plan, held: List[Binding], settings: Env.Settings) -> List[String]
  return held.map { |binding: Binding| binding.name } if held.size == 1

  moved: List[String] = []
  for half in [held.take(held.size / 2), held.drop(held.size / 2)]
    case first_check(session, bare.with(params: half), settings)
      Checks.Done(found) -> moved = moved.concat(found.moved)
      Checks.Failed(_) -> moved = moved.concat(moved_by_halves(session, bare, half, settings))
    end
  end

  moved
end

# An unknown name, checked again with every name of the session, so its help can name the one it is close to: the
# entry takes only the names it names (`planned`). The problem of the second check is taken only when it is the same
# problem at the same place.
def suggested(session: Session, plan: Plan, problem: Problems.Problem, settings: Env.Settings) -> Problems.Problem
  return problem if problem.code != "CHECK-UNKNOWN-NAME" or plan.params.size == plan.held.size

  case first_check(session, plan.with(params: plan.held.values), settings)
    Checks.Failed(again) ->
      if again.code == problem.code and again.file == problem.file and same_place?(again.span, problem.span)
        return again
      end

      problem
    Checks.Done(_) -> problem
  end
end

# The struct or enum that an item declares, by the name it has in the session's file.
def type_declared(item: Parser.EntryItem) -> List[String]
  case item.declaration
    some(decl) ->
      case Declarations.unwrap(decl)
        Ast.Decl.Struct(node) -> [node.name]
        Ast.Decl.Enum(node) -> [node.name]
        _ -> []
      end

    none -> []
  end
end

def alias_declared?(item: Parser.EntryItem) -> Bool
  case item.declaration
    some(decl) ->
      case Declarations.unwrap(decl)
        Ast.Decl.TypeAlias(_) -> true
        _ -> false
      end

    none -> false
  end
end

# The plan of an entry. Its parameters are the names of the session that its text names, so its cost does not grow
# with names it never uses; `held` has every name it keeps. An entry that declares a type also takes the
# names with a written type, which may change with it. A name rebound with a type (`x: String = ...`) at the top
# level of the entry is no parameter: the entry gives it its new type.
def planned(session: Session, text: String, items: List[Parser.EntryItem], dropped: List[String], number: Int) -> Plan
  first = session.lines
  lines = text.split("\n")
  added: List[Piece] = []
  statements: List[Piece] = []
  annotated: Set[String] = Set.new([])
  for item in items
    piece = piece_of(item, lines, first, session.folder)
    case item.declaration
      some(_) -> added = added.push(piece)
      none ->
        statements = statements.push(piece)
        case item.statement.unwrap!
          Ast.Stmt.Binding(node) ->
            if node.type.some?
              annotated = annotated.add(node.name)
            end

          _ -> annotated = annotated
        end
    end
  end

  replaced = Set.new(added.map { |piece: Piece| piece.name }.filter { |name: String| name != "" })
  imports = Set.new(session.pieces.filter { |piece: Piece| piece.name == "" }.map { |piece: Piece| piece.key })
  kept = session.pieces.filter { |piece: Piece| !replaced.include?(piece.name) }
  fresh = added.filter { |piece: Piece| piece.name != "" or !imports.include?(piece.key) }
  held = session.bindings
  for name in annotated.to_a.concat(dropped)
    held = held.delete(name)
  end

  named = words_of(text)
  params = held.values
  if named.size > 0
    typing = items.any? { |item: Parser.EntryItem| alias_declared?(item) or type_declared(item).size > 0 }
    params = held.values.filter do |binding: Binding|
      named.include?(binding.name) or (typing and binding.stands != "")
    end
  end

  shows = false
  if items.size > 0
    last = items[items.size - 1]
    case last.statement
      some(statement) ->
        case statement
          Ast.Stmt.Expression(_) -> shows = true
          _ -> shows = false
        end

      none -> shows = false
    end
  end

  declared = added.map { |piece: Piece| piece.name }.filter { |name: String| name != "" }
  layout = placed_pieces(kept.concat(fresh), session.next_id)
  Plan(
    number: number,
    pieces: layout.pieces,
    statements: statements,
    params: params,
    held: held,
    declared: declared,
    dropped: dropped,
    shows: shows,
    next_id: layout.next_id,
    placed: layout.ok,
    returns: Set.new(
      items.flat_map { |item: Parser.EntryItem| item.statement.map { |it| returned(it) }.unwrap_or([]) }
        .map { |start: Source.Position| "#{first + start.line}:#{start.column}" },
    ),
  )
end

# Where the value of each `return` of a statement starts, those of its lambdas and blocks left out.
def returned(statement: Ast.Stmt) -> List[Source.Position]
  case statement
    Ast.Stmt.Return(node) -> node.value.map { |value: Ast.Expr| [Ast.expr_span(value).start] }.unwrap_or([])
    Ast.Stmt.If(node) ->
      bodies = node.branches.map { |branch: Ast.IfBranch| branch.body }.push(node.else_body.unwrap_or([]))
      bodies.flat_map { |body: List[Ast.Stmt]| body.flat_map(&returned) }
    Ast.Stmt.While(node) -> node.body.flat_map(&returned)
    Ast.Stmt.For(node) -> node.body.flat_map(&returned)
    Ast.Stmt.Case(node) -> node.arms.flat_map { |arm: Ast.CaseArm| arm.body.flat_map(&returned) }
    _ -> []
  end
end

# The words of an entry's text, which hold every name of the session it reads or writes; none (all names) when it
# has a template (`<<~EAG`), whose tags are one token.
def words_of(text: String) -> Set[String]
  case Lexer.lex(text)
    Diag.Outcome.Failed(_) -> Set.new([])
    Diag.Outcome.Done(tokens) ->
      return Set.new([]) if tokens.any? { |token: Tokens.Token| token.kind == "eag" }

      Set.new(tokens.map { |token: Tokens.Token| bare_word(token.lexeme) })
  end
end

# A label (`x:`) without its colon.
def bare_word(lexeme: String) -> String
  return lexeme.slice(0, lexeme.length - 1) if lexeme.length > 1 and lexeme.end_with?(":")

  lexeme
end

# The lines of an item, which starts on line `span.start.line` of the entry, after `before` lines of the session. An
# import of a file from `folder` names it from the session's folder.
def piece_of(item: Parser.EntryItem, lines: List[String], before: Int, folder: String) -> Piece
  span = item.span
  text = lines.drop(span.start.line - 1).take(span.stop.line - span.start.line + 1).join("\n")
  line = before + span.start.line
  case item.declaration
    some(decl) ->
      Piece(
        name: Declarations.name_of(decl),
        text: imported_from(text, decl, folder),
        line: line,
        rank: rank_of(decl),
        key: import_key(decl, folder, text),
      )
    none -> Piece(name: "", text: text, line: line)
  end
end

# What an import imports: its path from the session's folder with the `.` and `..` parts folded, and its alias or
# names. Any other declaration is its text.
def import_key(decl: Ast.Decl, folder: String, text: String) -> String
  case Declarations.unwrap(decl)
    Ast.Decl.Import(node) ->
      path = node.path
      if folder != "" and !path.start_with?("std/") and !path.start_with?("pkg/")
        path = Paths.join(folder, path)
      end

      names = node.names.map { |entry: Ast.ImportName| "#{entry.name} as #{entry.local}" }.join(",")
      "#{normal_path(path)}|#{Declarations.alias_of(node)}|#{names}"
    _ -> text
  end
end

def normal_path(path: String) -> String
  kept: List[String] = []
  for part in path.split("/")
    if part == ".." and kept.size > 0 and kept[kept.size - 1] != ".."
      kept = kept.take(kept.size - 1)
    elsif part != "." and part != ""
      kept = kept.push(part)
    end
  end

  kept.join("/")
end

def imported_from(text: String, decl: Ast.Decl, folder: String) -> String
  return text if folder == ""

  case Declarations.unwrap(decl)
    Ast.Decl.Import(node) ->
      return text if node.path.start_with?("std/") or node.path.start_with?("pkg/")

      text.replace("\"#{node.path}\"", "\"#{Paths.join(folder, node.path)}\"")
    _ -> text
  end
end

def entry_name(plan: Plan) -> String = "#{ENTRY}#{plan.number}"

def record_name(plan: Plan) -> String = "#{RECORD}#{plan.number}"

def param_text(plan: Plan) -> String
  plan.params.map { |binding: Binding| "#{binding.name}: #{binding.type}" }.join(", ")
end

def rank_of(decl: Ast.Decl) -> Int
  case Declarations.unwrap(decl)
    Ast.Decl.Import(_) -> 0
    Ast.Decl.Reexport(_) -> 0
    Ast.Decl.Constant(_) -> 1
    Ast.Decl.Function(_) -> 3
    _ -> 2
  end
end

# The declarations of the file of `ranks` in the order a file takes them, each followed by a blank line.
def declarations(gen: Gen, plan: Plan, ranks: List[Int]) -> Gen
  lines: List[String] = []
  origins: List[Int] = []
  for piece in plan.pieces
    next if !ranks.include?(piece.rank)

    text = piece.lines
    if piece.count == 0
      text = piece.text.split("\n")
    end

    lines = lines.concat(text).push("")
    origins = origins.concat((piece.line...(piece.line + text.size)).to_a).push(1 - piece.line - text.size)
  end

  Gen(lines: gen.lines.concat(lines), origins: gen.origins.concat(origins))
end

# The pieces in rank order, those of a rank in the order they have.
def ranked(pieces: List[Piece]) -> List[Piece]
  found: List[List[Piece]] = [[], [], [], []]
  for piece in pieces
    found = found.set(piece.rank, found[piece.rank].push(piece))
  end

  found[0].concat(found[1]).concat(found[2]).concat(found[3])
end

def empty_gen() -> Gen = Gen(lines: [], origins: [])

# Lines that the user typed, from the session's line `line` on.
def add_text(gen: Gen, text: String, line: Int) -> Gen
  out = gen
  at = line
  for part in text.split("\n")
    out = Gen(lines: out.lines.push(part), origins: out.origins.push(at))
    at += 1
  end

  out
end

# A line the session writes, which stands at the session's line `line`: its origin is negative, so a span on it moves
# to the start of that line (its columns are not the user's).
def add_line(gen: Gen, text: String, line: Int) -> Gen
  Gen(lines: gen.lines.push(text), origins: gen.origins.push(-line))
end

def gen_text(gen: Gen) -> String = gen.lines.join("\n") + "\n"

def origin_map(gen: Gen) -> Map[Int, Int]
  lines: Map[Int, Int] = {}
  at = 1
  for origin in gen.origins
    lines = lines.put(at, origin)
    at += 1
  end

  lines
end

# The pieces in the order of the file (`declarations`), each lexed once and parsed again only when its place moved. A
# piece keeps its ids; when the ids handed out pass twice those the pieces hold, every piece is numbered again from 0.
def placed_pieces(given: List[Piece], first_free: Int) -> Layout
  pieces = ranked(given)
  live = 0
  for piece in pieces
    if piece.placed.some?
      live += piece.placed.unwrap!.next_id - piece.first_id
    end
  end

  out = pieces
  next_id = first_free
  if next_id > 2 * live + ID_SLACK
    out = out.map { |piece: Piece| piece.with(first_id: -1, placed: none) }
    next_id = 0
  end

  offset = 0
  line = 1
  placed: List[Piece] = []
  for piece in out
    case placed_at(piece, offset, line, next_id)
      none -> return Layout(pieces: pieces, next_id: first_free, ok: false)
      some(done) ->
        placed = placed.push(done)
        if piece.first_id < 0
          next_id = done.placed.unwrap!.next_id
        end

        # The piece's lines and the empty line after it.
        offset += done.chars + 2
        line += done.count + 1
    end
  end

  Layout(pieces: placed, next_id: next_id, ok: true)
end

# The piece parsed with its first line at `line` and its first character at `offset` of the file, from its ids or
# else from `free`; none when it does not lex or parse alone.
def placed_at(piece: Piece, offset: Int, line: Int, free: Int) -> Optional[Piece]
  lexed = piece
  if piece.count == 0
    # With the line break that ends it in the file, so the span of its declaration ends where the file's parse ends it.
    case Lexer.lex(piece.text + "\n")
      Diag.Outcome.Failed(_) -> return none
      Diag.Outcome.Done(tokens) ->
        words: Map[String, Bool] = {}
        for token in tokens
          words = words.put(bare_word(token.lexeme), true)
        end

        lines = piece.text.split("\n")
        lexed = piece.with(
          tokens: tokens,
          chars: piece.text.split("").size,
          count: lines.size,
          lines: lines,
          words: words,
          template: tokens.any? { |token: Tokens.Token| token.kind == "eag" },
        )
    end
  end

  if lexed.placed.some?
    was = lexed.placed.unwrap!
    return some(lexed) if was.offset == offset and was.line == line
  end

  first = lexed.first_id
  if first < 0
    first = free
  end

  case Parser.parse(lexed.tokens.map { |token: Tokens.Token| moved_token(token, offset, line) }, first)
    Diag.Outcome.Failed(_) -> none
    Diag.Outcome.Done(program) ->
      placed = Placed(
        offset: offset,
        line: line,
        declarations: program.declarations,
        start: program.span.start,
        next_id: program.id + 1,
      )

      some(lexed.with(first_id: first, placed: some(placed)))
  end
end

# A token of a text lexed from offset 0 and line 1, moved to start at `offset` and `line` (its columns stay).
def moved_token(token: Tokens.Token, offset: Int, line: Int) -> Tokens.Token
  value = token.value
  case token.value
    Tokens.Value.Eag(body) ->
      lines = body.lines.map { |eag: Tokens.EagLine| eag.with(start: moved_position(eag.start, offset, line)) }
      value = Tokens.Value.Eag(body.with(lines: lines))
    _ -> value = token.value
  end

  start = moved_position(token.span.start, offset, line)
  token.with(span: Source.Span(start: start, stop: moved_position(token.span.stop, offset, line)), value: value)
end

def moved_position(at: Source.Position, offset: Int, line: Int) -> Source.Position
  Source.Position(offset: at.offset + offset, line: at.line + line - 1, column: at.column)
end

# The front end over the file of an entry, whose declarations are the plan's pieces (`declarations` with every rank)
# and whose other lines the session writes for this entry. The pieces are taken parsed (Modules.Kept), so only those
# other lines are lexed and parsed. A type of those lines (the record of the second check) goes before the functions
# in the program, where a file has it. None when the plan is not placed or those lines do not parse alone: the caller
# then parses the file as a whole (`or_whole`), in the order a file has.
def front_of(session: Session, plan: Plan, gen: Gen, settings: Env.Settings) -> Optional[Front.Outcome]
  return none if !plan.placed

  text = gen_text(gen)
  settled = over(settings, session.file, text)

  declarations: List[Ast.Decl] = []
  functions: List[Ast.Decl] = []
  start: Optional[Source.Position] = none
  offset = 0
  lines = 0
  first_id = plan.next_id
  for piece in plan.pieces
    placed = piece.placed.unwrap!
    for decl in placed.declarations
      if piece.rank == 3
        functions = functions.push(decl)
      else
        declarations = declarations.push(decl)
      end
    end

    if start.none?
      start = some(placed.start)
    end

    if piece.first_id < first_id
      first_id = piece.first_id
    end

    offset += piece.chars + 2
    lines += piece.count + 1
  end

  rest = gen.lines.drop(lines).join("\n") + "\n"
  key = settled.workspace.real_path.call(session.file)
  case Lexer.lex(rest)
    Diag.Outcome.Failed(_) -> none
    Diag.Outcome.Done(tokens) ->
      moved = tokens.map { |token: Tokens.Token| moved_token(token, offset, lines + 1) }
      case Parser.parse(moved, plan.next_id)
        Diag.Outcome.Failed(_) -> none
        Diag.Outcome.Done(last) ->
          return none if !key.ok?

          span = Source.Span(start: start.unwrap_or(last.span.start), stop: last.span.stop)
          types = last.declarations.filter { |decl: Ast.Decl| rank_of(decl) < 3 }
          others = last.declarations.filter { |decl: Ast.Decl| rank_of(decl) == 3 }
          program = Ast.Program(
            id: last.id,
            declarations: declarations.concat(types).concat(functions).concat(others),
            module_doc: none,
            span: span,
          )

          kept = Modules.Kept(text: text, first_id: first_id, program: program, tested: false)
          parses = Modules.Parses(kept: {key.unwrap!: kept}, top: last.id + 1)
          some(Front.query_cached(Cache.empty().with(parses: parses), session.file, settled))
      end
  end
end

# The outcome of front_of, or else the front end over the file parsed as a whole.
def or_whole(outcome: Optional[Front.Outcome], session: Session, gen: Gen, settings: Env.Settings) -> Front.Outcome
  case outcome
    some(done) -> done
    none -> Front.query_file(session.file, over(settings, session.file, gen_text(gen)))
  end
end

# The first check: the entry's statements in a function that returns nothing. A last expression that the checker
# refuses to drop (a pure call, a Result) is checked again, discarded with `_ =`, which a Void one could not be.
def first_check(session: Session, plan: Plan, settings: Env.Settings) -> Checks
  checked = checked_once(session, plan, settings, false)
  case checked
    Checks.Failed(problem) ->
      if plan.shows and (problem.code == "CHECK-UNUSED-VALUE" or problem.code == "CHECK-UNUSED-RESULT")
        return checked_once(session, plan, settings, true)
      end

      checked
    Checks.Done(_) -> checked
  end
end

def checked_once(session: Session, plan: Plan, settings: Env.Settings, discard: Bool) -> Checks
  line = session.lines + 1
  gen = declarations(empty_gen(), plan, [0, 1, 2, 3])
  gen = add_line(gen, "def #{entry_name(plan)}(#{param_text(plan)}) -> Void", line)
  at = 0
  for statement in plan.statements
    if discard and at == plan.statements.size - 1
      gen = wrapped(gen, "_ = (", statement, ")")
    else
      gen = add_text(gen, statement.text, statement.line)
    end

    at += 1
  end

  gen = add_line(gen, "end", line)
  case or_whole(front_of(session, plan, gen, settings), session, gen, settings)
    Front.Outcome.Rejected(problem) ->
      if problem.code == "CHECK-TYPE-MISMATCH" and problem.signature.start_with?("#{entry_name(plan)}(")
        # The value of a `return`, which the function around the entry does not take.
        start = problem.span.start
        if plan.returns.include?("#{origin_map(gen).get(start.line, 0)}:#{start.column}")
          problem = problem.with(message: NO_RETURN, help: Diag.Help.NoHelp)
        end
      end

      Checks.Failed(mapped_problem(session, problem, gen))
    Front.Outcome.Done(front) -> Checks.Done(found_in(session, plan, front, gen_text(gen)))
  end
end

# The lines of a statement between a line before it and one after it, which the session writes.
def wrapped(gen: Gen, before: String, statement: Piece, after: String) -> Gen
  out = add_line(gen, before, statement.line)
  out = add_text(out, statement.text, statement.line)
  add_line(out, after, statement.line + statement.text.split("\n").size - 1)
end

# The type of the shown value and the names the entry binds, with their types: a name of the session keeps its type,
# and a new one, or one rebound with a type, has the type the checker gave its value (or the type written). A name
# whose type cannot be written (it holds Unknown, or a type that the file does not reach) is not kept.
def found_in(session: Session, plan: Plan, front: Front.Checked, text: String) -> Found
  written = TypeAt.written_prefixes(front.linked)
  types = front.checked.types
  body = entry_body(front, entry_name(plan))
  shown = ""
  inspected = false
  if plan.shows and body.size > 0
    value = last_value(body[body.size - 1])
    if value.some?
      type = types[Ast.expr_id(value.unwrap!)]
      if !T.is?(type, "Void") and !T.is?(type, "Unknown")
        shown = T.to_text_as(type, written)
        inspected = names_in(type).any? { |name: String| !reached?(front.linked.modules[0], name, written) }
      end
    end
  end

  bindings = plan.params
  skipped: List[String] = []
  slot = session.slots
  for statement in body
    case statement
      Ast.Stmt.Binding(node) ->
        known = node.name == "_" or bindings.any? { |binding: Binding| binding.name == node.name }
        if !known
          value_type = types[Ast.expr_id(node.value)]
          bound = front.checked.bound.get(node.id, [])
          if bound.size > 0
            value_type = bound[0]
          end

          type = T.to_text_as(value_type, written)
          stands = ""
          if node.type.some?
            span = node.type.unwrap!.span
            type = one_line(text.slice(span.start.offset, span.stop.offset - span.start.offset))
            stands = T.debug_text(value_type)
          elsif names_in(value_type).any? { |name: String| !reached?(front.linked.modules[0], name, written) }
            skipped = skipped.push(node.name)
            next
          end

          if !type.include?("Unknown") and !T.debug_text(value_type).include?("Unknown")
            old = session.bindings.get(node.name)
            number = slot
            if old.some?
              number = old.unwrap!.slot
            else
              slot += 1
            end

            types_named = names_in(value_type)
            bindings = bindings.push(
              Binding(name: node.name, type: type, slot: number, types: types_named, stands: stands),
            )
          end
        end

      _ -> next
    end
  end

  Found(shown: shown, bindings: bindings, skipped: skipped, moved: moved_in(plan, front), inspected: inspected)
end

# The text of a type on one line, as each name of an entry and its type take one line of the file: its tokens, without
# its comments and line breaks.
def one_line(type: String) -> String
  return type if !type.include?("\n")

  case Lexer.lex(type)
    Diag.Outcome.Failed(_) -> type
    Diag.Outcome.Done(tokens) ->
      kept = tokens.filter { |token: Tokens.Token| !["NL", "DOC", "EOF"].include?(token.kind) }
      kept.map { |token: Tokens.Token| token.lexeme }.join("").replace(",", ", ")
  end
end

# Whether the session's file writes the struct or enum `name` with its text in `written`: a type of its own or of the
# language, one of a file imported under an alias, or one imported by its name.
def reached?(root: Linker.LinkedModule, name: String, written: Map[String, String]) -> Bool
  return true if !name.start_with?("@")

  text = T.to_text_as(T.Type.Struct(name, []), written)
  text.include?(".") or root.named.get(text, "") == name
end

# The parameters of the entry whose written type stands for another type than when they were bound.
def moved_in(plan: Plan, front: Front.Checked) -> List[String]
  params = entry_function(front, entry_name(plan)).map { |node: Ast.FunctionDecl| node.params }.unwrap_or([])
  moved: List[String] = []
  at = 0
  for binding in plan.params
    now = front.checked.bound.get(params[at].id, [])
    if binding.stands != "" and now.map(&T.debug_text) != [binding.stands]
      moved = moved.push(binding.name)
    end

    at += 1
  end

  moved
end

def entry_body(front: Front.Checked, name: String) -> List[Ast.Stmt]
  entry_function(front, name).map { |node: Ast.FunctionDecl| node.body }.unwrap_or([])
end

def entry_function(front: Front.Checked, name: String) -> Optional[Ast.FunctionDecl]
  for decl in front.linked.modules[0].declarations
    case Declarations.unwrap(decl)
      Ast.Decl.Function(node) -> return some(node) if node.name == name

      _ -> next
    end
  end

  none
end

def last_value(statement: Ast.Stmt) -> Optional[Ast.Expr]
  case statement
    Ast.Stmt.Expression(node) -> some(node.value)
    Ast.Stmt.Return(node) -> node.value
    Ast.Stmt.Binding(node) ->
      return some(node.value) if node.name == "_"

      none
    _ -> none
  end
end

# The second check, which builds what the child runs: the entry's function returns a struct of the value to show and
# of every name. A new name whose type the session's file cannot write (a type private to an imported file) is not
# kept, and a value to show of such a type is shown by its text.
def second(session: Session, text: String, plan: Plan, found: Found, settings: Env.Settings) -> Attempt
  second_with(session, text, plan, found, settings, found.inspected)
end

def second_with(
  session: Session,
  text: String,
  plan: Plan,
  found: Found,
  settings: Env.Settings,
  inspected: Bool,
) -> Attempt
  line = session.lines + 1
  record = record_name(plan)
  # The record goes before the functions; with the pieces placed, it is written after them (as the first check has
  # the entry), so they stand where they stood, and front_of puts it before them in the program.
  gen = declarations(empty_gen(), plan, [0, 1, 2])
  if plan.placed
    gen = declarations(gen, plan, [3])
  end

  # A codec has no inspect form, so a value with one is shown by its type.
  codec = found.shown.replace("[", " ").split(" ").include?("Codec")
  shown_type = found.shown
  if shown_type == "" or shown_type == "String" or inspected or codec
    shown_type = "String"
  end

  gen = add_line(gen, "struct #{record}", line)
  gen = add_line(gen, "  #{SHOWN}: #{shown_type}", line)
  shown_line = gen.lines.size
  fields: Map[Int, String] = {}
  at = 0
  for binding in found.bindings
    gen = add_line(gen, "  #{binding.name}: #{binding.type}", line)
    if at >= plan.params.size
      fields = fields.put(gen.lines.size, binding.name)
    end

    at += 1
  end

  gen = add_line(gen, "end", line)
  gen = add_line(gen, "", line)
  if !plan.placed
    gen = declarations(gen, plan, [3])
  end

  gen = add_line(gen, "def #{entry_name(plan)}(#{param_text(plan)}) -> #{record}", line)
  value = "\"\""
  at = 0
  for statement in plan.statements
    last = at == plan.statements.size - 1
    if last and codec
      gen = wrapped(gen, "_ = (", statement, ")")
      value = "\"#{found.shown}\""
    elsif last and found.shown != ""
      closing = ")"
      if found.shown == "String" or inspected
        closing = ").inspect"
      end

      gen = wrapped(gen, "#{SHOWN} = (", statement, closing)
      value = SHOWN
    else
      gen = add_text(gen, statement.text, statement.line)
    end

    at += 1
  end

  values = found.bindings.map { |binding: Binding| "#{binding.name}: #{binding.name}" }
  gen = add_line(gen, "#{record}(#{[SHOWN + ": " + value].concat(values).join(", ")})", line)
  gen = add_line(gen, "end", line)
  outcome = front_of(session, plan, gen, settings)
  # Parsed as a whole, the file needs the record before the functions.
  if outcome.none? and plan.placed
    return second_with(session, text, plan.with(placed: false), found, settings, inspected)
  end

  case or_whole(outcome, session, gen, settings)
    Front.Outcome.Rejected(problem) ->
      if session_file?(session, problem.file)
        unwritten = fields.get(problem.span.start.line)
        if unwritten.some?
          kept = found.bindings.filter { |binding: Binding| binding.name != unwritten.unwrap! }
          skipped = found.skipped.push(unwritten.unwrap!)
          return second_with(session, text, plan, found.with(bindings: kept, skipped: skipped), settings, inspected)
        end

        if problem.span.start.line == shown_line and !inspected and found.shown != ""
          return second_with(session, text, plan, found, settings, true)
        end
      end

      # Only a `return` meets the struct that the session writes around an entry.
      if problem.message.include?(record)
        return Attempt.Refused(mapped_problem(session, problem.with(message: NO_RETURN), gen))
      end

      Attempt.Refused(mapped_problem(session, problem, gen))
    Front.Outcome.Done(front) -> built(session, text, plan, found, front, gen, settings)
  end
end

def built(
  session: Session,
  text: String,
  plan: Plan,
  found: Found,
  front: Front.Checked,
  gen: Gen,
  settings: Env.Settings,
) -> Attempt
  unchanged = unchanged_functions(session, plan)
  case Lowering.lower_from(front.linked, front.checked, [entry_name(plan)], unchanged, session.defaults)
    Lowering.Lowered.Failed(problem) -> Attempt.Refused(mapped_problem(session, problem, gen))
    Lowering.Lowered.Done(program) ->
      after = typed(session, text)
      merged = Image.merge(
        session.image,
        program,
        entry_name(plan),
        front.linked.modules[0].file,
        after.text,
        origin_map(gen),
        session.lines + 1,
        references(front.linked),
        unchanged,
      )

      if merged.clash != ""
        name = T.display_name(merged.clash)
        message = "#{name} was a struct in this session, and only a new session can declare an enum of that name"
        return Attempt.Refused(session_problem(session, "REPL-KIND-CHANGE", message))
      end

      # The record of the entry before is no longer declared, and no name holds one.
      stale: List[Binding] = []
      if merged.changed.any? { |name: String| !name.start_with?(RECORD) }
        stale = plan.held.values.filter { |binding: Binding| !current?(binding, merged.ran) }
      end

      return Attempt.Stale(stale.map { |binding: Binding| binding.name }) if stale.size > 0

      over = Writer.write_over(merged.program, settings.version, session.image.tables)
      case over.written
        Writer.Written.Failed(problem) -> Attempt.Refused(problem)
        Writer.Written.Done(bytes) ->
          ran = Image.written(merged.ran, merged.program, over.tables)
          loaded = Image.written(merged.loaded, merged.program, over.tables)
          bindings = (
            found.bindings
              .take(plan.params.size)
              .concat(found.bindings.drop(plan.params.size).map { |binding: Binding| with_entries(binding, ran) })
          )

          top = session.slots
          for binding in bindings
            if binding.slot + 1 > top
              top = binding.slot + 1
            end
          end

          kept = session.bindings
          # A name that is not kept is bound no more, or it would give the value it had before.
          for name in plan.dropped.concat(found.skipped)
            kept = kept.delete(name)
          end

          for binding in bindings
            kept = kept.put(binding.name, binding)
          end

          Attempt.Done(
            Compiled.Run(
              Request(
                bytes: bytes,
                entry: merged.entry,
                reads: plan.params.map { |binding: Binding| binding.slot },
                writes: bindings.map { |binding: Binding| binding.slot },
                shown: found.shown,
                bound: bindings.drop(plan.params.size),
                declared: plan.declared,
                dropped: plan.dropped,
                skipped: found.skipped,
                ran: after.with(
                  pieces: plan.pieces,
                  bindings: kept,
                  entries: plan.number,
                  slots: top,
                  image: ran,
                  next_id: plan.next_id,
                ),
                loaded: after.with(entries: plan.number, image: loaded),
              ),
            ),
          )
      end
  end
end

# The functions of the session that the image holds as this entry would lower them, so they are not lowered again. A
# function is lowered again when the entry declares or drops its name, when the image lacks it, when it or one of
# its blocks reads a slot (the slot of a constant is set by the first entry that reaches it, so its number may change,
# Image.readers), when it is not a plain function or has a template (whose tags are one token), and when it names a
# function lowered again, a name that the entry declares or drops, or a name an import binds (an imported file is read
# again for each entry, so its functions may change), since the image may give that one a new number. None when the
# entry adds an import.
def unchanged_functions(session: Session, plan: Plan) -> Set[String]
  none_kept: Set[String] = Set.new([])
  return none_kept if !plan.placed

  imports = Set.new(session.pieces.filter { |piece: Piece| piece.name == "" }.map { |piece: Piece| piece.key })
  return none_kept if plan.pieces.any? { |piece: Piece| piece.name == "" and !imports.include?(piece.key) }

  now = Set.new(plan.pieces.map { |piece: Piece| piece.name })
  dropped = session.pieces.map { |piece: Piece| piece.name }.filter { |name: String| !now.include?(name) }
  imported = plan.pieces.filter { |piece: Piece| piece.name == "" }.flat_map { |piece: Piece| piece.words.keys }
  changed = Set.new(plan.declared.concat(dropped).concat(imported))
  for piece in plan.pieces
    next if piece.rank != 3

    held = session.image.functions.has_key?(piece.name) and !session.image.readers.include?(piece.name)
    if !held or !plain_function?(piece)
      changed = changed.add(piece.name)
    end
  end

  # A pass over the pieces marks the users that follow what it marked; most entries need one or two. A longer chain
  # (callers before their callees) goes on through an index of the pieces by the words they hold.
  growing = true
  passes = 0
  while growing and passes < 2
    growing = false
    passes += 1
    for piece in plan.pieces
      next if piece.name == "" or changed.include?(piece.name)

      if names_any?(piece, changed)
        changed = changed.add(piece.name)
        growing = true
      end
    end
  end

  if growing
    changed = named_closure(plan.pieces, changed)
  end

  names = plan.pieces.filter { |piece: Piece| piece.rank == 3 and !changed.include?(piece.name) }
  Set.new(names.map { |piece: Piece| piece.name })
end

# Whether the piece names one of `names`, looked up from the smaller side.
def names_any?(piece: Piece, names: Set[String]) -> Bool
  return names.to_a.any? { |name: String| piece.words.has_key?(name) } if names.size < piece.words.size

  piece.words.keys.any? { |word: String| names.include?(word) }
end

# `changed` with every piece that names one of its names, also through the pieces added.
def named_closure(pieces: List[Piece], changed: Set[String]) -> Set[String]
  named_by: Map[String, List[String]] = {}
  for piece in pieces
    next if piece.name == ""

    for word in piece.words.keys
      named_by = named_by.put(word, named_by.get(word, []).push(piece.name))
    end
  end

  found = changed
  work = changed.to_a
  while work.size > 0
    name = work[work.size - 1]
    work = work.take(work.size - 1)
    for user in named_by.get(name, [])
      if !found.include?(user)
        found = found.add(user)
        work = work.push(user)
      end
    end
  end

  found
end

def plain_function?(piece: Piece) -> Bool
  case piece.placed
    some(placed) ->
      return false if placed.declarations.size != 1 or piece.template

      case Declarations.unwrap(placed.declarations[0])
        Ast.Decl.Function(node) -> node.native.none?
        _ -> false
      end

    none -> false
  end
end

def with_entries(binding: Binding, image: Image.Image) -> Binding
  binding.with(entries: Image.entries(image, binding.types))
end

# Whether the types a name holds values of are still the current ones of their names.
def current?(binding: Binding, image: Image.Image) -> Bool
  return true if binding.entries.size == 0

  now = Image.entries(image, binding.entries.keys)
  return false if now.size != binding.entries.size

  binding.entries.keys.all? { |name: String| now[name] == binding.entries[name] }
end

# The structs and enums a type names.
def names_in(type: T.Type) -> List[String]
  inner = T.args(type).flat_map(&names_in)
  case type
    T.Type.Struct(name, _) -> inner.push(name)
    T.Type.Enum(name, _) -> inner.push(name)
    T.Type.Map(key, value) -> names_in(key).concat(names_in(value))
    T.Type.ATS(key, value) -> names_in(key).concat(names_in(value))
    T.Type.Fn(params, result) -> params.flat_map(&names_in).concat(names_in(result))
    T.Type.Opaque(_) -> []
    T.Type.Var(_) -> []
    _ -> inner_names(type)
  end
end

def inner_names(type: T.Type) -> List[String]
  case type
    T.Type.Result(item) -> names_in(item)
    T.Type.Optional(item) -> names_in(item)
    T.Type.Task(item) -> names_in(item)
    T.Type.Channel(item) -> names_in(item)
    T.Type.Address(item) -> names_in(item)
    T.Type.Lazy(item) -> names_in(item)
    T.Type.Codec(item) -> names_in(item)
    T.Type.List(item) -> names_in(item)
    T.Type.Set(item) -> names_in(item)
    _ -> []
  end
end

# For each struct and enum of the program's files, the types its fields or payloads name, through type aliases.
def references(linked: Linker.Linked) -> Map[String, List[String]]
  aliases: Map[String, Ast.TypeRef] = {}
  for module in linked.modules
    for decl in module.declarations
      case Declarations.unwrap(decl)
        Ast.Decl.TypeAlias(node) -> aliases = aliases.put(node.name, node.target)
        _ -> next
      end
    end
  end

  refs: Map[String, List[String]] = {}
  for module in linked.modules
    for decl in module.declarations
      case Declarations.unwrap(decl)
        Ast.Decl.Struct(node) ->
          refs = refs.put(node.name, node.fields.flat_map { |field: Ast.FieldDecl| ref_names(field.type, aliases, 0) })
        Ast.Decl.Enum(node) ->
          payloads = node.variants.flat_map { |variant: Ast.EnumVariant| variant.payload_types }
          refs = refs.put(node.name, payloads.flat_map { |ref: Ast.TypeRef| ref_names(ref, aliases, 0) })
        _ -> next
      end
    end
  end

  refs
end

# The names a written type names, each alias with the names of what it stands for (at most 64 aliases deep).
def ref_names(ref: Ast.TypeRef, aliases: Map[String, Ast.TypeRef], depth: Int) -> List[String]
  inner = ref.args.flat_map { |arg: Ast.TypeRef| ref_names(arg, aliases, depth) }.push(ref.name)
  target = aliases.get(ref.name)
  return inner if target.none? or depth >= 64

  inner.concat(ref_names(target.unwrap!, aliases, depth + 1))
end

# The problem of the file at the lines of the session; a problem of an imported file stays as it is. The function
# that the session writes around an entry is not named.
def mapped_problem(session: Session, problem: Problems.Problem, gen: Gen) -> Problems.Problem
  return problem if !session_file?(session, problem.file)

  lines = origin_map(gen)
  fallback = session.lines + 1
  labels = problem.labels.map { |label: Problems.Label| label.with(span: mapped_span(label.span, lines, fallback)) }
  placed(session, problem.with(span: mapped_span(problem.span, lines, fallback), labels: labels))
end

# A problem at lines of the session, in the file that `:load` entered them from when it did.
def placed(session: Session, problem: Problems.Problem) -> Problems.Problem
  out = problem
  if out.signature.start_with?(ENTRY)
    out = out.with(signature: "")
  end

  line = out.span.start.line
  for load in session.loads
    if line >= load.first and line < load.first + load.count
      shift = load.first - 1
      labels = out.labels.map { |label: Problems.Label| label.with(span: shifted(label.span, shift)) }
      return out.with(file: load.file, span: shifted(out.span, shift), labels: labels)
    end
  end

  out
end

def shifted(span: Source.Span, shift: Int) -> Source.Span
  Source.Span(
    start: span.start.with(line: span.start.line - shift),
    stop: span.stop.with(line: span.stop.line - shift),
  )
end

def mapped_span(span: Source.Span, lines: Map[Int, Int], fallback: Int) -> Source.Span
  Image.moved_span(span, lines, fallback)
end

# A problem of the entry's own text, whose lines start after the session's.
def moved_problem(session: Session, problem: Problems.Problem) -> Problems.Problem
  placed(session, problem.with(span: shifted(problem.span, -session.lines)))
end

# A problem of the session at the first line of the entry.
def session_problem(session: Session, code: String, message: String) -> Problems.Problem
  start = Source.Position(offset: 0, line: session.lines + 1, column: 1)
  span = Source.Span(start: start, stop: start)
  placed(session, Problems.problem(session.file, "", code, message, span, Diag.Help.NoHelp))
end

def not_expression(session: Session, text: String) -> Problems.Problem
  start = Source.Position(offset: 0, line: session.lines + 1, column: 1)
  stop = Source.Position(offset: text.length, line: session.lines + 1, column: text.split("\n")[0].length + 1)
  Problems.problem(
    session.file,
    "",
    "REPL-USAGE",
    ":type takes an expression",
    Source.Span(start: start, stop: stop),
    Diag.Help.NoHelp,
  )
end
