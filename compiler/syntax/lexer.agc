## Turns the text of a source file into tokens, or into the first lexing diagnostic (LEX- codes).

import Diag from "../diagnostics/diagnostic"
import Source from "source"
import Tokens from "token"
import Unicode from "unicode"

## The name of the heredoc whose body is a template (docs/grammar/04-lexical.md): the lexer keeps its lines as written
## in one `eag` token and the parser expands it (eag.agc).
EAG_HEREDOC = "EAG"

## The tokens of a text and its plain comments, in source order (`lex_with_comments`).
struct Scanned
  tokens: List[Tokens.Token]
  comments: List[Tokens.Comment]
end

## Whether `word` is a reserved word, which the lexer gives a token of its own kind and never a name.
def keyword?(word: String) -> Bool = WORD_ACTIONS.get(word, 0) > 0

## Lexes a source text into its tokens, or the first `LEX-` diagnostic.
def lex(text: String) -> Diag.Outcome[List[Tokens.Token]]
  case lex_with_comments(text)
    Diag.Outcome.Failed(problem) -> Diag.Outcome.Failed(problem)
    Diag.Outcome.Done(scanned) -> Diag.Outcome.Done(scanned.tokens)
  end
end

## Lexes a source text like `lex`, and also gives its plain comments, which `lex` drops: the side list that the
## formatter attaches to the tree. The tokens are the ones `lex` gives.
def lex_with_comments(text: String) -> Diag.Outcome[Scanned]
  input = new_input(text)
  first = Lexed(tokens: [], comments: [], delimiters: [], index: 0, line: 1, line_start: 0)
  case lex_from(input, first, -1)
    Diag.Outcome.Failed(problem) -> Diag.Outcome.Failed(problem)
    Diag.Outcome.Done(lexed) ->
      here = Source.position(lexed.index, lexed.line, lexed.line_start)
      case finish(input, lexed.tokens, lexed.delimiters, here)
        Diag.Outcome.Failed(problem) -> Diag.Outcome.Failed(problem)
        Diag.Outcome.Done(tokens) -> Diag.Outcome.Done(Scanned(tokens: tokens, comments: lexed.comments))
      end
  end
end

private

## The token kind of each operator and bracket.
OPERATOR_KINDS = {
  "->": "arrow", "==": "equal", "!=": "not-equal", "<=": "less-equal", ">=": "greater-equal", "&&": "and", "||": "or",
  "!": "not", "+=": "plus-assign", "-=": "minus-assign", "*=": "multiply-assign", "/=": "divide-assign",
  "%=": "modulo-assign", "(": "left-paren", ")": "right-paren", "[": "left-bracket", "]": "right-bracket",
  "{": "left-brace", "}": "right-brace", ",": "comma", ":": "colon", ".": "dot", "..": "dot-dot", "...": "dot-dot-dot",
  "=": "assign", "+": "plus", "-": "minus", "*": "multiply", "/": "divide", "%": "modulo", "<": "less", ">": "greater",
  "&": "ampersand", "|": "pipe", "|>": "pipe-forward", "&.": "safe-dot", "@": "at",
}

## What a word does: 1 for a keyword, 2 for a keyword that opens a block (`end` closes it), 3 for `end`. A name is
## not in the map (0).
WORD_ACTIONS = {
  "import": 1, "export": 1, "def": 2, "struct": 2, "enum": 2, "case": 2, "do": 2, "end": 3, "if": 2, "elsif": 1,
  "else": 1, "while": 2, "for": 2, "in": 1, "return": 1, "try": 1, "true": 1, "false": 1, "nil": 1, "and": 1, "or": 1,
  "not": 1, "comptime": 1,
}

## The characters of a name after its first one: letters, digits and `_`. Never the sentinel `""`: a name scan stops at
## the end of the text only because the sentinel is in no set.
NAME_CHARS = Set.new("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_".split(""))

## The characters a lowercase name starts with. Never the sentinel `""`, as for NAME_CHARS.
NAME_STARTS = Set.new("abcdefghijklmnopqrstuvwxyz_".split(""))

## The characters of a number: digits and `_`. Never the sentinel `""`, as for NAME_CHARS.
NUMBER_CHARS = Set.new("0123456789_".split(""))
DIGITS = Set.new("0123456789".split(""))

## The base of each radix prefix letter after a `0`, in either case: `0x`, `0b`, `0o`.
RADIX_BASES = {"x": 16, "X": 16, "b": 2, "B": 2, "o": 8, "O": 8}

## The name of each base in messages, with its article.
RADIX_NAMES = {16: "a hex", 2: "a binary", 8: "an octal"}

## The digits up to base 16 by value; a letter is read in either case.
HEX_DIGITS = "0123456789abcdef"

## The largest Int, the bound of a radix literal that fits.
INT_MAX = 9223372036854775807

## The most significant digits a radix literal may have for its exact decimal value to be worked out, by base: enough
## for every value up to 2^64, so the least Int and the range check see the digits a decimal literal gives. A longer
## literal is far outside the range and keeps its own text (radix_value), so lexing stays linear.
RADIX_EXACT_DIGITS = {16: 17, 2: 65, 8: 22}

## Where a comment or a doc line ends: a line break, or the sentinel that follows the last character of the text.
LINE_ENDS = Set.new(["\n", "\r", ""])

## Where the plain text of a string ends: `"`, `#`, `\`, a line break, or the sentinel.
STRING_STOPS = Set.new(["\"", "#", "\\", "\n", "\r", ""])

## Where the plain text of a heredoc line ends: `#`, `\`, a line break, or the sentinel. A `"` is plain text there.
HEREDOC_STOPS = Set.new(["#", "\\", "\n", "\r", ""])

## The capitals that start a heredoc name. Never the sentinel, as for NAME_CHARS.
HEREDOC_UPPER = Set.new("ABCDEFGHIJKLMNOPQRSTUVWXYZ".split(""))

## The characters of a heredoc name after its first one: capitals, digits and `_`. Never the sentinel.
HEREDOC_NAME_CHARS = Set.new("ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_".split(""))

## What follows a `\` in a string, and the character it stands for.
ESCAPES = {"\"": "\"", "\\": "\\", "#": "#", "n": "\n", "r": "\r", "t": "\t"}

## The ASCII characters of each class but `Other`, as one string per class.
CLASS_CHARACTERS: Map[String, CharClass] = {
  "\t ": CharClass.Blank,
  "\n\r": CharClass.Newline,
  "#": CharClass.Hash,
  "ABCDEFGHIJKLMNOPQRSTUVWXYZ": CharClass.NameUpper,
  "abcdefghijklmnopqrstuvwxyz_": CharClass.NameLower,
  "0123456789": CharClass.Digit,
  "\"": CharClass.Quote,
  "([{": CharClass.Opening,
  ")]": CharClass.Closing,
  "}": CharClass.CloseBrace,
  "<": CharClass.Less,
  ",:.=+-*/%>&|!@": CharClass.Operator,
}

## The class of each ASCII character; any other character is `Other`. Built from the strings above, not by testing all
## 128 codes: the front end builds it at every start, a cache hit included (#1471).
CLASSES: Map[String, CharClass] = CLASS_CHARACTERS.keys.reduce({}) do |classes, characters|
  characters.split("").reduce(classes) do |found, character| found.put(character, CLASS_CHARACTERS[characters]) end
end

## The operators and brackets of one character.
SINGLE_LEXEMES = [
  "(", ")", "[", "]", "{", "}", ",", ":", ".", "=", "+", "-", "*", "/", "%", "<", ">", "&", "|", "!", "@",
]

## The operators of two characters.
PAIR_LEXEMES = ["->", "==", "!=", "<=", ">=", "&&", "||", "&.", "+=", "-=", "*=", "/=", "%=", "..", "|>"]

## The operator or bracket that a character writes alone, by that character.
SINGLE_OPS: Map[String, Op] = SINGLE_LEXEMES.reduce({}) do |ops, lexeme|
  value = Tokens.Value.Text(lexeme)
  ops.put(lexeme, Op(kind: OPERATOR_KINDS.get(lexeme, ""), lexeme: lexeme, value: value, width: 1))
end

## The operators of two characters, by their text.
PAIR_OPS: Map[String, Op] = PAIR_LEXEMES.reduce({}) do |ops, lexeme|
  value = Tokens.Value.Text(lexeme)
  ops.put(lexeme, Op(kind: OPERATOR_KINDS.get(lexeme, ""), lexeme: lexeme, value: value, width: 2))
end

## The second characters of the operators of two characters, so that one lookup tells an operator that stops at one
## character.
PAIR_SECONDS = Set.new(["=", ">", "&", "|", "."])

## The only operator of three characters.
ELLIPSIS = Op(kind: "dot-dot-dot", lexeme: "...", value: Tokens.Value.Text("..."), width: 3)

## The token kinds that can end an expression: a line that starts with `.name` or `|>` continues a line that ends in
## one, and a `/` after one is division; after any other token a `/` starts a regex literal.
ENDS_EXPRESSION = Set.new([
  "name", "type-name", "integer", "float", "string", "interp-end", "right-paren", "right-bracket", "right-brace",
  "end", "true", "false", "nil", "regex", "eag",
])

## The flags a regex literal may end with: `i` (ignore case) and `m` (`.` matches a newline).
REGEX_FLAGS = Set.new(["i", "m"])

## The keywords that start the head of a block: a leading dot or `|>` on the line after one is not a continuation.
BLOCK_HEADS = Set.new(["if", "elsif", "while", "case", "for"])

## The opener that each closing bracket needs on top of the frames.
OPENERS = {")": "(", "]": "[", "}": "{"}

## The frame of the `{` that opens the body of a lambda (`->(x) { ... }`). Its body holds statements, so a line break
## inside it is a statement break, as in a block; a `}` closes it as it closes a map literal.
LAMBDA_BODY = "->"

## The frame of the `{` that opens a block after a name (`xs.map { |x| ... }`): a body of statements, as a lambda's.
## Before a `{`, a name token is always the end of a call: a map literal never follows one.
BRACE_BLOCK = "{|"

## The default of a table lookup that cannot miss.
NO_OP = Op(kind: "", lexeme: "", value: Tokens.Value.NoValue, width: 1)

## No heredoc body waits to be skipped.
NO_RESUME = Resume(offset: -1, line: 0, line_start: 0)

## The frame on top of an empty stack: the top level counts as a block, so a line break there is a statement break.
ROOT = Frame(kind: "kw", start: Source.Position(offset: 0, line: 1, column: 1), inside: -1)

# An open bracket (`(`, `[`, `{`), an interpolation (`#`) or a block (`kw`), and
# where it opened. `inside` is the stack index of the innermost `#` frame at or
# below this one (-1 if none), fixed when the frame is pushed. It keeps the
# per-line "am I inside an interpolation" check O(1): scanning the stack for
# it on every line break made a deeply nested file quadratic.
struct Frame
  kind: String
  start: Source.Position
  inside: Int
end

# One piece of a string literal: from the opening quote (or the `}` that ends
# an interpolation) to the closing quote or the next `#{`. `start` is where the
# whole literal began, for the "unterminated" span.
struct StringPiece
  kind: String
  value: String
  token_end: Int
  next: Int
  opens: Bool
  start: Source.Position
end

# A scanned `##` block: where it stops, the line state there, its text and what
# follows it.
struct DocScan
  stop: Int
  line: Int
  line_start: Int
  text: String
  next: String
end

# What a string piece changes in the main loop: the tokens and frames so far, and where scanning goes on.
struct Progress
  tokens: List[Tokens.Token]
  delimiters: List[Frame]
  index: Int
end

# Where the lexer goes on at the next line break of the line that holds a heredoc opener: after the end line of the
# last heredoc of that line. `offset` is -1 when no heredoc waits. The line number and line start are those of
# `offset`, kept apart because a heredoc that ends the file may have no line break after its end line.
struct Resume
  offset: Int
  line: Int
  line_start: Int
end

# The state of the main loop between two runs: the tokens and frames so far, and where scanning goes on.
struct Lexed
  tokens: List[Tokens.Token]
  comments: List[Tokens.Comment]
  delimiters: List[Frame]
  index: Int
  line: Int
  line_start: Int
end

# One body line of a heredoc: where it starts, where its text starts after the spaces, where it stops (before the
# line break) and its line number.
struct BodyLine
  start: Int
  text_start: Int
  stop: Int
  line: Int
end

# The body of a heredoc: its lines and where the lexer resumes after its end line.
struct Body
  lines: List[BodyLine]
  resume: Resume
end

# What a heredoc gives the main loop: its tokens, where its opener `<<~NAME` ends and the resume point.
struct Heredoc
  tokens: List[Tokens.Token]
  index: Int
  resume: Resume
end

# The string pieces of a heredoc so far: the tokens, the text since the last piece and the number of pieces made.
struct Pending
  tokens: List[Tokens.Token]
  parts: List[String]
  pieces: Int
end

# An operator or bracket, with its token kind and value ready: the main loop makes no string or value for it.
struct Op
  kind: String
  lexeme: String
  value: Tokens.Value
  width: Int
end

# The kind of a character at the start of a token; `lex` dispatches on it.
# `Operator` is every operator character but the brackets.
enum CharClass
  Blank
  Newline
  Hash
  NameUpper
  NameLower
  Digit
  Quote
  Less
  Opening
  Closing
  CloseBrace
  Operator
  Other
end

# What never changes while one text is lexed: the text and its characters
# (positions count characters), followed by three sentinels (""), so a scan or a
# look-ahead of up to two characters needs no bounds check: "" is in no
# character set. `size` is the number of characters, without the sentinels.
# `lines` are the lines of the text, for a comment or a doc line to end at the
# length of its line instead of a scan; it is empty when the text has a CR,
# which can end a line early (`by_lines` is false then).
struct Input
  text: String
  chars: List[String]
  size: Int
  lines: List[String]
  by_lines: Bool
end

# The main loop, from the state `state` to the end of the text. A heredoc runs it again for each `#{...}` of its body
# with `stop_depth` set to the number of frames with the interpolation's `#` frame on top: the `}` that finds that
# many frames closes the interpolation and ends the run. The main run passes -1, which no depth equals.
def lex_from(input: Input, state: Lexed, stop_depth: Int) -> Diag.Outcome[Lexed]
  chars = input.chars
  size = input.size
  text = input.text
  tokens = state.tokens
  comments = state.comments
  delimiters = state.delimiters
  # The size of `delimiters` and its last frame (ROOT when empty), kept beside it so that a bracket or a line break
  # reads them without a call.
  depth = delimiters.size
  top = frame_on_top(delimiters, depth)
  index = state.index
  line = state.line
  line_start = state.line_start
  # The heredocs of the line being lexed ask to skip their bodies at its line break.
  resume = NO_RESUME
  # The index in `tokens` of the first token of the statement being lexed, for the block-head test of a leading dot.
  head_at = tokens.size
  # The depth of the frame of the `while`, `for` or `case` head being lexed (-1 when none): a `do` that ends a line
  # of that head (`while c do`) belongs to it and opens no second frame, since one `end` closes both. The head lasts
  # until the line break of its statement, so a head split inside brackets (`case [`, `x,`, `][0] do`) keeps it.
  head_depth = -1
  # The column of a character is its offset plus this, a sum where the line start would need a subtraction and an
  # addition; it changes where `line_start` does.
  column_base = 1 - line_start
  # A lambda: the depth of the frame of its parameter list while it is open (-1 otherwise), and the index in `tokens`
  # of the token right after that list once it closes, where a `{` opens the lambda's body.
  params_depth = -1
  body_at = -1
  # The arms for names, operators, brackets and line breaks (nine of ten tokens) do their work in place: a call
  # costs a few VM steps, and the lexer makes a token every 5 characters or so (docs/vm-benchmarks.md, "The
  # lexer"). The arms for strings, numbers and docs call a function: they are rare.
  # An arm may read up to `index + 2` with no bounds test: the sentinels after the text (see Input) cover it.
  while index < size
    char = chars[index]
    case CLASSES.get(char, CharClass.Other)
      CharClass.NameLower ->
        start = Source.Position(offset: index, line: line, column: index + column_base)
        stop = index + 1
        while NAME_CHARS.include?(chars[stop])
          stop += 1
        end

        # A name may end in `?` or `!`, except that `!=` is the operator.
        mark = chars[stop]
        if mark == "?" or (mark == "!" and chars[stop + 1] != "=")
          stop += 1
          mark = chars[stop]
        end

        lexeme = text.slice(index, stop - index)
        kind = "name"
        action = WORD_ACTIONS.get(lexeme, 0)
        if action > 0
          kind = lexeme
          if action == 2 and lexeme == "do" and depth == head_depth and head_do?(chars, stop)
            head_depth = -1
          elsif action == 2 and !modifier?(tokens, lexeme)
            if lexeme == "while" or lexeme == "for" or lexeme == "case"
              head_depth = depth + 1
            end

            top = Frame(kind: "kw", start: start, inside: top.inside)
            delimiters = delimiters.push(top)
            depth += 1
          elsif action == 3 and depth > 0 and top.kind == "kw"
            depth -= 1
            delimiters = delimiters.take(depth)
            top = frame_on_top(delimiters, depth)
          end
        end

        tokens = tokens.push(
          Tokens.Token(
            kind: kind,
            lexeme: lexeme,
            value: Tokens.Value.Text(lexeme),
            span: Source.Span(
              start: start,
              stop: Source.Position(offset: stop, line: line, column: stop + column_base),
            ),
          ),
        )

        index = stop
        if mark == " "
          index += 1
        end

      CharClass.Blank ->
        index += 1
        while chars[index] == " " or chars[index] == "\t"
          index += 1
        end

      CharClass.Operator ->
        if char == "/" and regex_start?(tokens, chars[index + 1], index)
          case scan_regex(input, index, line, line_start)
            Diag.Outcome.Failed(problem) -> return Diag.Outcome.Failed(problem)
            Diag.Outcome.Done(found) ->
              tokens = tokens.push(found)
              index = found.span.stop.offset
          end

          next
        end

        op = SINGLE_OPS.get(char, NO_OP)
        ahead = chars[index + 1]
        mark = ahead
        if PAIR_SECONDS.include?(ahead)
          op = PAIR_OPS.get(char + ahead, op)
          if op.width == 2 and char == "." and chars[index + 2] == "."
            op = ELLIPSIS
          end

          mark = chars[index + op.width]
        end

        stop = index + op.width
        kind = op.kind
        # A `->` where no expression ends just before it starts a lambda; after one (a case pattern, the parameter
        # list of a def) it is the arrow, and so it is after the `if` of a case guard that lacks its condition.
        if kind == "arrow" and (tokens.size == 0 or lambda_after?(tokens[tokens.size - 1].kind))
          kind = "lambda-arrow"
        end

        tokens = tokens.push(
          Tokens.Token(
            kind: kind,
            lexeme: op.lexeme,
            value: op.value,
            span: Source.Span(
              start: Source.Position(offset: index, line: line, column: index + column_base),
              stop: Source.Position(offset: stop, line: line, column: stop + column_base),
            ),
          ),
        )

        index = stop
        if mark == " "
          index += 1
        end

      CharClass.NameUpper ->
        word = type_name_token(input, index, line, column_base)
        tokens = tokens.push(word)
        index = word.span.stop.offset
      CharClass.Opening ->
        op = SINGLE_OPS.get(char, NO_OP)
        opening = operator_token(op, index, line, column_base)
        kind = op.lexeme
        after_lambda = tokens.size > 0 and tokens[tokens.size - 1].kind == "lambda-arrow"
        if char == "{" and (after_lambda or tokens.size == body_at)
          kind = LAMBDA_BODY
        elsif char == "{" and tokens.size > 0 and tokens[tokens.size - 1].kind == "name"
          kind = BRACE_BLOCK
        elsif char == "(" and after_lambda
          params_depth = depth + 1
        end

        top = Frame(kind: kind, start: opening.span.start, inside: top.inside)
        delimiters = delimiters.push(top)
        depth += 1
        tokens = tokens.push(opening)
        index += 1
      CharClass.Closing ->
        if top.kind != OPENERS.get(char, "")
          return Diag.Outcome.Failed(unmatched(delimiters, index, char, line, column_base))
        end

        tokens = tokens.push(operator_token(SINGLE_OPS.get(char, NO_OP), index, line, column_base))
        if depth == params_depth
          params_depth = -1
          body_at = tokens.size
        end

        depth -= 1
        delimiters = delimiters.take(depth)
        top = frame_on_top(delimiters, depth)
        index += 1
      CharClass.CloseBrace ->
        if depth == stop_depth
          # The end of the `#{...}` of a heredoc: its caller goes on with the text of the line.
          return Diag.Outcome.Done(
            Lexed(
              tokens: tokens,
              comments: comments,
              delimiters: delimiters.take(depth - 1),
              index: index + 1,
              line: line,
              line_start: line_start,
            ),
          )
        end

        # A `}` that closes an interpolation continues the string, not a map.
        case close_brace(input, tokens, delimiters, index, line, line_start)
          Diag.Outcome.Failed(problem) -> return Diag.Outcome.Failed(problem)
          Diag.Outcome.Done(progress) ->
            tokens = progress.tokens
            delimiters = progress.delimiters
            depth = delimiters.size
            top = frame_on_top(delimiters, depth)
            index = progress.index
        end

      CharClass.Quote ->
        case scan_piece(input, tokens, delimiters, index, line, line_start)
          Diag.Outcome.Failed(problem) -> return Diag.Outcome.Failed(problem)
          Diag.Outcome.Done(progress) ->
            tokens = progress.tokens
            delimiters = progress.delimiters
            depth = delimiters.size
            top = frame_on_top(delimiters, depth)
            index = progress.index
        end

      CharClass.Newline ->
        start = Source.Position(offset: index, line: line, column: index + column_base)
        # A CR must come with its LF, and a line break cannot sit inside a string interpolation (any `#`
        # frame on the stack: only string pieces push or pop them).
        lexeme = "\n"
        next = index + 1
        if char == "\r"
          return Diag.Outcome.Failed(lone_carriage_return(start)) if chars[next] != "\n"

          lexeme = "\r\n"
          next += 1
        end

        return Diag.Outcome.Failed(unterminated(delimiters[top.inside].start, start)) if top.inside >= 0

        newline_end = Source.Position(offset: next, line: line + 1, column: 1)
        index = next
        line += 1
        line_start = next
        if resume.offset >= 0
          # The heredocs of the line that just ended have their bodies after it: go on after the last end line.
          index = resume.offset
          line = resume.line
          line_start = resume.line_start
          resume = NO_RESUME
        end

        column_base = 1 - line_start
        if top.kind == "kw" or top.kind == LAMBDA_BODY or top.kind == BRACE_BLOCK
          # A line that starts with `.name` or `|>` continues the line before, so its NL is dropped. It needs a token
          # that can end an expression just before (not an NL, so a blank line ends the statement, nor a `do` or an
          # operator), and the line is not the head of an `if`, `while`, `case` or `for` (a dot on the first line of
          # its body is then a stray dot, not a change of the condition); the parser rejects any other leading dot.
          joined = false
          if tokens.size > 0 and ENDS_EXPRESSION.include?(tokens[tokens.size - 1].kind)
            joined = continuation_follows?(chars, index) and !ends_in_type?(tokens) and !block_head?(tokens, head_at)
          end

          if !joined
            tokens = tokens.push(
              Tokens.Token(
                kind: "NL",
                lexeme: lexeme,
                value: Tokens.Value.NoValue,
                span: Source.Span(start: start, stop: newline_end),
              ),
            )

            head_at = tokens.size
            head_depth = -1
          end
        end

      CharClass.Hash ->
        if chars[index + 1] == "#" and only_blanks?(chars, line_start, index)
          scan = scan_doc(input, index, line, line_start)
          tokens = tokens.push(doc_token(input, scan, index, line, line_start))
          index = scan.stop
          line = scan.line
          line_start = scan.line_start
          column_base = 1 - line_start
        else
          stop = line_end(input, index, line, line_start)
          comments = comments.push(
            Tokens.Comment(
              text: text.slice(index, stop - index),
              own_line: only_blanks?(chars, line_start, index),
              span: Source.Span(
                start: Source.Position(offset: index, line: line, column: index + column_base),
                stop: Source.Position(offset: stop, line: line, column: stop + column_base),
              ),
            ),
          )

          index = stop
        end

      CharClass.Digit ->
        case scan_number(input, index, line, line_start)
          Diag.Outcome.Failed(problem) -> return Diag.Outcome.Failed(problem)
          Diag.Outcome.Done(number) ->
            tokens = tokens.push(number)
            index = number.span.stop.offset
        end

      CharClass.Less ->
        ahead = chars[index + 1]
        if ahead == "<" and heredoc_opener?(chars, index)
          case scan_heredoc(input, tokens, delimiters, resume, index, line, line_start)
            Diag.Outcome.Failed(problem) -> return Diag.Outcome.Failed(problem)
            Diag.Outcome.Done(found) ->
              tokens = found.tokens
              index = found.index
              resume = found.resume
          end
        else
          op = SINGLE_OPS.get(char, NO_OP)
          if ahead == "="
            op = PAIR_OPS.get("<=", op)
          end

          tokens = tokens.push(operator_token(op, index, line, column_base))
          index += op.width
        end

      CharClass.Other ->
        start = Source.Position(offset: index, line: line, column: index + column_base)
        return Diag.Outcome.Failed(unexpected_character(char, start, Source.position(index + 1, line, line_start)))
    end
  end

  if stop_depth >= 0
    # The text ended inside the `#{` of a heredoc line; a line break would have been reported first.
    here = Source.position(index, line, line_start)
    return Diag.Outcome.Failed(unterminated(delimiters[stop_depth - 1].start, here))
  end

  Diag.Outcome.Done(
    Lexed(
      tokens: tokens,
      comments: comments,
      delimiters: delimiters,
      index: index,
      line: line,
      line_start: line_start,
    ),
  )
end

# The text as a list of characters (positions count characters) and the sentinels
# that end it, and its lines when no CR can end one early.
def new_input(text: String) -> Input
  chars = text.split("")
  by_lines = !text.include?("\r")
  lines: List[String] = []
  if by_lines
    lines = text.split("\n")
  end

  Input(text: text, chars: chars.concat(["", "", ""]), size: chars.size, lines: lines, by_lines: by_lines)
end

# The end of the text: a last NL at statement level, then EOF, unless a
# delimiter is still open.
def finish(
  input: Input,
  tokens: List[Tokens.Token],
  delimiters: List[Frame],
  here: Source.Position,
) -> Diag.Outcome[List[Tokens.Token]]
  closed = tokens
  if statement_level?(delimiters) and !ends_with_newline?(tokens)
    closed = closed.push(token(input.text, "NL", Tokens.Value.NoValue, here, here))
  end

  opening = innermost_bracket(delimiters)
  return Diag.Outcome.Failed(unclosed(delimiters[opening], here)) if opening >= 0

  Diag.Outcome.Done(closed.push(token(input.text, "EOF", Tokens.Value.NoValue, here, here)))
end

# The offset where the comment or doc text that is at `from` ends: the line break, or the end of the text. A line
# knows its length, so this costs no scan of the characters.
def line_end(input: Input, from: Int, line: Int, line_start: Int) -> Int
  return line_start + input.lines[line - 1].length if input.by_lines

  skip_until(input.chars, from, LINE_ENDS)
end

# The DOC token of a scanned `##` block; its span ends where the block ends.
def doc_token(input: Input, scan: DocScan, first: Int, line: Int, line_start: Int) -> Tokens.Token
  block = Tokens.DocBlock(text: scan.text, next: scan.next)
  start = Source.position(first, line, line_start)
  stop = Source.position(scan.stop, scan.line, scan.line_start)
  token(input.text, "DOC", Tokens.Value.Doc(block), start, stop)
end

# A name that starts with an upper-case letter: it takes no `?` or `!` and is never a keyword.
def type_name_token(input: Input, first: Int, line: Int, column_base: Int) -> Tokens.Token
  chars = input.chars
  stop = first + 1
  while NAME_CHARS.include?(chars[stop])
    stop += 1
  end

  lexeme = input.text.slice(first, stop - first)
  Tokens.Token(
    kind: "type-name",
    lexeme: lexeme,
    value: Tokens.Value.Text(lexeme),
    span: Source.Span(
      start: Source.Position(offset: first, line: line, column: first + column_base),
      stop: Source.Position(offset: stop, line: line, column: stop + column_base),
    ),
  )
end

# An integer or float starting at `first`. A `_` must sit between two digits.
def scan_number(input: Input, first: Int, line: Int, line_start: Int) -> Diag.Outcome[Tokens.Token]
  chars = input.chars
  return scan_radix(input, first, line, line_start) if chars[first] == "0" and RADIX_BASES.has_key?(chars[first + 1])

  index = skip_in(chars, first, NUMBER_CHARS)
  fractional = chars[index] == "." and NUMBER_CHARS.include?(chars[index + 1])
  if fractional
    index = skip_in(chars, index + 1, NUMBER_CHARS)
  end

  # An exponent needs a digit before the `e` and after the optional sign, as in Ruby (`1e5` is a Float, `1.e5` is
  # not); the sign is not a separate token.
  exponent = exponent_start(chars, index)
  if exponent >= 0
    index = skip_in(chars, exponent, NUMBER_CHARS)
  end

  start = Source.position(first, line, line_start)
  stop = Source.position(index, line, line_start)
  if invalid_separator?(chars, first, index)
    return Diag.Outcome.Failed(
      Diag.fail(
        "LEX-INVALID-NUMBER",
        "a \"_\" in a number must sit between two digits",
        span(start, stop),
        Diag.Help.Hint("write digit groups like 1_000 or 0.000_5; remove the extra \"_\""),
      ),
    )
  end

  digits = input.text.slice(first, index - first).replace("_", "")
  if fractional or exponent >= 0
    return Diag.Outcome.Done(token(input.text, "float", Tokens.Value.Real(digits.to_f!), start, stop))
  end

  Diag.Outcome.Done(token(input.text, "integer", integer_value(digits), start, stop))
end

# A hex, binary or octal integer: `0x`, `0b` or `0o` (either case) and digits of that base, with a `_` only between two
# digits, as in Ruby. Every name character after the prefix belongs to the literal, so `0b102` is one bad literal, not
# `0b10` and a name. Each problem is LEX-INVALID-NUMBER on the whole literal.
def scan_radix(input: Input, first: Int, line: Int, line_start: Int) -> Diag.Outcome[Tokens.Token]
  chars = input.chars
  base = RADIX_BASES[chars[first + 1]]
  stop = skip_in(chars, first + 2, NAME_CHARS)
  start = Source.position(first, line, line_start)
  end_at = Source.position(stop, line, line_start)
  digits: List[Int] = []
  for index in (first + 2)...stop
    char = chars[index]
    if char == "_"
      if index == first + 2 or index + 1 == stop or chars[index + 1] == "_"
        return Diag.Outcome.Failed(
          Diag.fail(
            "LEX-INVALID-NUMBER",
            "a \"_\" in a number must sit between two digits",
            span(start, end_at),
            Diag.Help.Hint("write digit groups like 0xFFFF_FFFF or 0b1010_1010; remove the extra \"_\""),
          ),
        )
      end
    else
      value = HEX_DIGITS.index_of(char.downcase).unwrap_or(16)
      if value >= base
        return Diag.Outcome.Failed(
          Diag.fail(
            "LEX-INVALID-NUMBER",
            "\"#{char}\" is not #{RADIX_NAMES[base]} digit",
            span(start, end_at),
            Diag.Help.Hint("hex digits are 0-9 and a-f, octal 0-7, binary 0 and 1"),
          ),
        )
      end

      digits = digits.push(value)
    end
  end

  if digits.empty?
    return Diag.Outcome.Failed(
      Diag.fail(
        "LEX-INVALID-NUMBER",
        "#{input.text.slice(first, 2)} needs at least one digit",
        span(start, end_at),
        Diag.Help.Hint("write a number such as 0xFF, 0b1010 or 0o755"),
      ),
    )
  end

  prefix = input.text.slice(first, 2).downcase
  Diag.Outcome.Done(token(input.text, "integer", radix_value(digits, base, prefix), start, end_at))
end

# Scans one piece of a string literal. It starts after the opening `"`, or
# after the `}` that ends an interpolation (then the top frame is the `#`
# frame that holds the literal's start). The loop jumps from one special
# character to the next, so plain text costs one table lookup per character;
# only an escape, a `#` or the end of the piece needs a decision.
def scan_string(
  input: Input,
  delimiters: List[Frame],
  at_index: Int,
  line: Int,
  line_start: Int,
) -> Diag.Outcome[StringPiece]
  chars = input.chars
  size = input.size
  first = chars[at_index] == "\""
  string_start = Source.position(at_index, line, line_start)
  if !first
    string_start = delimiters[delimiters.size - 1].start
  end

  parts: List[String] = []
  index = at_index + 1
  segment = index
  while true
    index = skip_until(chars, index, STRING_STOPS)
    stopper = chars[index]
    if index == size or stopper == "\n" or stopper == "\r"
      return Diag.Outcome.Failed(unterminated(string_start, Source.position(index, line, line_start)))
    end

    if stopper == "\""
      kind = "interp-end"
      if first
        kind = "string"
      end

      value = parts.push(input.text.slice(segment, index - segment)).join("")
      return Diag.Outcome.Done(
        StringPiece(
          kind: kind,
          value: value,
          token_end: index + 1,
          next: index + 1,
          opens: false,
          start: string_start,
        ),
      )
    elsif stopper == "#" and chars[index + 1] == "{"
      kind = "interp-middle"
      if first
        kind = "interp-start"
      end

      value = parts.push(input.text.slice(segment, index - segment)).join("")
      return Diag.Outcome.Done(
        StringPiece(kind: kind, value: value, token_end: index, next: index + 2, opens: true, start: string_start),
      )
    elsif stopper == "\\"
      decoded = ""
      if index + 1 < size
        decoded = ESCAPES.get(chars[index + 1], "")
      end

      return Diag.Outcome.Failed(bad_escape(input, index, line, line_start)) if decoded == ""

      parts = parts.push(input.text.slice(segment, index - segment)).push(decoded)
      index += 2
      segment = index
    else
      index += 1
    end
  end

  Diag.Outcome.Failed(unterminated(string_start, Source.position(index, line, line_start)))
end

# The diagnostic for the `\` at `index`: it ends the text, or the next
# character is not an escape. An escaped line break ends on the next line.
def bad_escape(input: Input, index: Int, line: Int, line_start: Int) -> Diag.Diagnostic
  escape_start = Source.position(index, line, line_start)
  if index + 1 == input.size
    return Diag.fail(
      "LEX-INVALID-ESCAPE",
      "incomplete string escape",
      span(escape_start, Source.position(index + 1, line, line_start)),
      Diag.Help.NoHelp,
    )
  end

  stop = Source.position(index + 2, line, line_start)
  if input.chars[index + 1] == "\n"
    stop = Source.Position(offset: index + 2, line: line + 1, column: 1)
  end

  # The message is a backslash followed by the escaped character, such as: unsupported escape \q
  Diag.fail(
    "LEX-INVALID-ESCAPE",
    "unsupported escape \\#{input.chars[index + 1]}",
    span(escape_start, stop),
    Diag.Help.NoHelp,
  )
end

# The token of a string piece. A string cannot span lines, so the line is the
# one the piece started on.
def piece_token(input: Input, piece: StringPiece, first: Int, line: Int, line_start: Int) -> Tokens.Token
  start = Source.position(first, line, line_start)
  stop = Source.position(piece.token_end, line, line_start)
  token(input.text, piece.kind, Tokens.Value.Text(piece.value), start, stop)
end

# The token of an operator or bracket of the table, from `index`.
def operator_token(op: Op, index: Int, line: Int, column_base: Int) -> Tokens.Token
  stop = index + op.width
  Tokens.Token(
    kind: op.kind,
    lexeme: op.lexeme,
    value: op.value,
    span: Source.Span(
      start: Source.Position(offset: index, line: line, column: index + column_base),
      stop: Source.Position(offset: stop, line: line, column: stop + column_base),
    ),
  )
end

# The diagnostic for a `)`, `]` or `}` that finds a different frame on top: `LEX-UNMATCHED-DELIMITER`.
def unmatched(delimiters: List[Frame], index: Int, char: String, line: Int, column_base: Int) -> Diag.Diagnostic
  help = Diag.Help.NoHelp
  if char == "}" and statement_level?(delimiters)
    help = Diag.Help.Hint("blocks end with \"end\", not \"}\"")
  end

  Diag.fail(
    "LEX-UNMATCHED-DELIMITER",
    "unmatched #{char} delimiter",
    span(
      Source.Position(offset: index, line: line, column: index + column_base),
      Source.Position(offset: index + 1, line: line, column: index + 1 + column_base),
    ),
    help,
  )
end

# A `}`: it ends a string interpolation when a `#` frame is on top, and closes a `{` otherwise.
def close_brace(
  input: Input,
  tokens: List[Tokens.Token],
  delimiters: List[Frame],
  index: Int,
  line: Int,
  line_start: Int,
) -> Diag.Outcome[Progress]
  return scan_piece(input, tokens, delimiters, index, line, line_start) if in_interpolation?(delimiters)

  kind = frame_on_top(delimiters, delimiters.size).kind
  if kind != "{" and kind != LAMBDA_BODY and kind != BRACE_BLOCK
    return Diag.Outcome.Failed(unmatched(delimiters, index, "}", line, 1 - line_start))
  end

  closing = operator_token(SINGLE_OPS.get("}", NO_OP), index, line, 1 - line_start)
  Diag.Outcome.Done(Progress(tokens: tokens.push(closing), delimiters: pop(delimiters), index: index + 1))
end

# One string piece, from the `"` or the `}` at `index`: its token, and the frames
# it closes (the `#` of the `}`) and opens (a `#{`).
def scan_piece(
  input: Input,
  tokens: List[Tokens.Token],
  delimiters: List[Frame],
  index: Int,
  line: Int,
  line_start: Int,
) -> Diag.Outcome[Progress]
  case scan_string(input, delimiters, index, line, line_start)
    Diag.Outcome.Failed(problem) -> Diag.Outcome.Failed(problem)
    Diag.Outcome.Done(piece) ->
      frames = delimiters
      if input.chars[index] == "}"
        frames = pop(frames)
      end

      if piece.opens
        frames = open_frame(frames, "#", piece.start)
      end

      Diag.Outcome.Done(
        Progress(
          tokens: tokens.push(piece_token(input, piece, index, line, line_start)),
          delimiters: frames,
          index: piece.next,
        ),
      )
  end
end

# Whether the `<<` at `index` starts a heredoc opener or a mistake for one: `<<~`, `<<NAME` or `<<-NAME`. Every other
# `<<` stays two `<` tokens, which the parser reports for `xs << x` with a help of its own.
def heredoc_opener?(chars: List[String], index: Int) -> Bool
  third = chars[index + 2]
  return true if third == "~" or HEREDOC_UPPER.include?(third)

  third == "-" and HEREDOC_UPPER.include?(chars[index + 3])
end

# The heredoc `<<~NAME` at `index` (25.10): its string tokens, which stand where the opener stands, and where the lexer
# resumes after its end line. The rest of the opener line is lexed by the main loop and its line break jumps over the
# body (see Resume). `resume` is what an earlier heredoc of the same line left: this body starts there.
def scan_heredoc(
  input: Input,
  tokens: List[Tokens.Token],
  delimiters: List[Frame],
  resume: Resume,
  index: Int,
  line: Int,
  line_start: Int,
) -> Diag.Outcome[Heredoc]
  chars = input.chars
  start = Source.position(index, line, line_start)
  if chars[index + 2] != "~"
    width = 2
    if chars[index + 2] == "-"
      width = 3
    end

    return Diag.Outcome.Failed(heredoc_form(span(start, Source.position(index + width, line, line_start))))
  end

  name_stop = skip_in(chars, index + 4, HEREDOC_NAME_CHARS)
  if !HEREDOC_UPPER.include?(chars[index + 3]) or NAME_CHARS.include?(chars[name_stop])
    return Diag.Outcome.Failed(heredoc_name(span(start, Source.position(index + 3, line, line_start))))
  end

  opener = span(start, Source.position(name_stop, line, line_start))
  # The body starts on the next line, and an interpolation ends on its line: a heredoc inside one cannot end.
  inside = innermost_interpolation(delimiters)
  return Diag.Outcome.Failed(unterminated(delimiters[inside].start, opener.stop)) if inside >= 0

  name = input.text.slice(index + 3, name_stop - index - 3)
  case heredoc_body(input, name, resume, line, line_start, opener)
    Diag.Outcome.Failed(problem) -> Diag.Outcome.Failed(problem)
    Diag.Outcome.Done(body) ->
      # A template of one line has no string literal to write instead: it is `<%= ... %>` with no tag-free form.
      return Diag.Outcome.Failed(heredoc_one_line(opener)) if body.lines.size < 2 and name != EAG_HEREDOC

      if name == EAG_HEREDOC
        return Diag.Outcome.Done(
          Heredoc(tokens: tokens.push(eag_token(input, body.lines, opener)), index: name_stop, resume: body.resume),
        )
      end

      case heredoc_tokens(input, tokens, delimiters, body.lines, opener)
        Diag.Outcome.Failed(problem) -> Diag.Outcome.Failed(problem)
        Diag.Outcome.Done(made) -> Diag.Outcome.Done(Heredoc(tokens: made, index: name_stop, resume: body.resume))
      end
  end
end

# The body lines of the heredoc `name` that is opened on `line`, up to its end line (only spaces and the name), and the
# point after it. The first body line starts after the line break of the opener line, or where `resume` says. A tab in
# the leading whitespace of any line is LEX-HEREDOC-INDENT; the end of the text before the end line is
# LEX-UNTERMINATED-HEREDOC. The end line may be the last line of the file, with no line break.
def heredoc_body(
  input: Input,
  name: String,
  resume: Resume,
  line: Int,
  line_start: Int,
  opener: Source.Span,
) -> Diag.Outcome[Body]
  chars = input.chars
  size = input.size
  first = resume
  if resume.offset < 0
    stop = line_end(input, opener.stop.offset, line, line_start)
    following = next_line_start(chars, size, stop)
    if following < 0
      return Diag.Outcome.Failed(lone_carriage_return(Source.position(stop, line, line_start))) if stop < size

      return Diag.Outcome.Failed(unterminated_heredoc(opener, name))
    end

    first = Resume(offset: following, line: line + 1, line_start: following)
  end

  lines: List[BodyLine] = []
  cursor = first.offset
  number = first.line
  while cursor < size
    text_start = cursor
    while chars[text_start] == " "
      text_start += 1
    end

    if chars[text_start] == "\t"
      return Diag.Outcome.Failed(heredoc_indent(Source.position(text_start, number, cursor)))
    end

    stop = skip_until(chars, text_start, LINE_ENDS)
    following = next_line_start(chars, size, stop)
    if following < 0 and stop < size
      return Diag.Outcome.Failed(lone_carriage_return(Source.position(stop, number, cursor)))
    end

    if stop - text_start == name.length and input.text.slice(text_start, name.length) == name
      after = Resume(offset: following, line: number + 1, line_start: following)
      if following < 0
        after = Resume(offset: stop, line: number, line_start: cursor)
      end

      return Diag.Outcome.Done(Body(lines: lines, resume: after))
    end

    lines = lines.push(BodyLine(start: cursor, text_start: text_start, stop: stop, line: number))
    cursor = following
    number += 1
    if following < 0
      cursor = size
    end
  end

  Diag.Outcome.Failed(unterminated_heredoc(opener, name))
end

# The token of an `<<~EAG` heredoc: its lexeme is the opener, and its value the lines as written with the indentation
# to remove, so the tags keep their columns.
def eag_token(input: Input, lines: List[BodyLine], opener: Source.Span) -> Tokens.Token
  written = lines.map do |body: BodyLine|
    Tokens.EagLine(
      text: input.text.slice(body.start, body.stop - body.start),
      start: Source.Position(offset: body.start, line: body.line, column: 1),
    )
  end

  value = Tokens.Value.Eag(Tokens.EagBody(lines: written, indent: common_indent(lines)))
  token(input.text, "eag", value, opener.start, opener.stop)
end

# The string tokens of a heredoc: the text of its body lines with the common indentation removed, one `\n` after each
# line, split around the `#{...}` of the lines. Every piece takes the span of the opener, so that the nodes the parser
# builds from them stay on the opener line; the tokens of an interpolation keep their own place in the body.
def heredoc_tokens(
  input: Input,
  tokens: List[Tokens.Token],
  delimiters: List[Frame],
  lines: List[BodyLine],
  opener: Source.Span,
) -> Diag.Outcome[List[Tokens.Token]]
  indent = common_indent(lines)
  pending = Pending(tokens: tokens, parts: [], pieces: 0)
  for body in lines
    case heredoc_line(input, delimiters, pending, body, indent, opener)
      Diag.Outcome.Failed(problem) -> return Diag.Outcome.Failed(problem)
      Diag.Outcome.Done(next) -> pending = next
    end
  end

  kind = "string"
  if pending.pieces > 0
    kind = "interp-end"
  end

  Diag.Outcome.Done(pending.tokens.push(heredoc_piece(input, opener, kind, pending.parts)))
end

# The fewest leading spaces of the lines that have text; blank lines do not count, and they become empty lines.
def common_indent(lines: List[BodyLine]) -> Int
  indent = -1
  for body in lines
    width = body.text_start - body.start
    if body.text_start < body.stop and (indent < 0 or width < indent)
      indent = width
    end
  end

  return 0 if indent < 0

  indent
end

# One body line: its text after `indent` spaces is added to the pending text, cut at each `#{`, whose tokens come from
# a run of the main loop that ends at the matching `}`. Escapes are those of a string, and a `"` needs none.
def heredoc_line(
  input: Input,
  delimiters: List[Frame],
  pending: Pending,
  body: BodyLine,
  indent: Int,
  opener: Source.Span,
) -> Diag.Outcome[Pending]
  chars = input.chars
  tokens = pending.tokens
  parts = pending.parts
  pieces = pending.pieces
  if body.text_start == body.stop
    return Diag.Outcome.Done(Pending(tokens: tokens, parts: parts.push("\n"), pieces: pieces))
  end

  segment = body.start + indent
  cursor = skip_until(chars, segment, HEREDOC_STOPS)
  while cursor < body.stop
    stopper = chars[cursor]
    if stopper == "#" and chars[cursor + 1] == "{"
      kind = "interp-middle"
      if pieces == 0
        kind = "interp-start"
      end

      parts = parts.push(input.text.slice(segment, cursor - segment))
      tokens = tokens.push(heredoc_piece(input, opener, kind, parts))
      parts = []
      pieces += 1
      frames = open_frame(delimiters, "#", Source.position(cursor, body.line, body.start))
      # A `#` in the interpolation would comment out its `}`, so the run finds no comment.
      inner = Lexed(
        tokens: tokens,
        comments: [],
        delimiters: frames,
        index: cursor + 2,
        line: body.line,
        line_start: body.start,
      )

      case lex_from(input, inner, frames.size)
        Diag.Outcome.Failed(problem) -> return Diag.Outcome.Failed(problem)
        Diag.Outcome.Done(lexed) ->
          tokens = lexed.tokens
          segment = lexed.index
      end

      cursor = skip_until(chars, segment, HEREDOC_STOPS)
    elsif stopper == "\\"
      decoded = ESCAPES.get(chars[cursor + 1], "")
      return Diag.Outcome.Failed(bad_escape(input, cursor, body.line, body.start)) if decoded == ""

      parts = parts.push(input.text.slice(segment, cursor - segment)).push(decoded)
      segment = cursor + 2
      cursor = skip_until(chars, segment, HEREDOC_STOPS)
    else
      cursor = skip_until(chars, cursor + 1, HEREDOC_STOPS)
    end
  end

  parts = parts.push(input.text.slice(segment, body.stop - segment)).push("\n")
  Diag.Outcome.Done(Pending(tokens: tokens, parts: parts, pieces: pieces))
end

def heredoc_piece(input: Input, opener: Source.Span, kind: String, parts: List[String]) -> Tokens.Token
  token(input.text, kind, Tokens.Value.Text(parts.join("")), opener.start, opener.stop)
end

# Whether a / at offset starts a regex: no token before it ends an expression, so it cannot be a division. `//`, `/*`
# and `*/` stay two operators: an empty regex or one that starts with * is never valid, and the parser explains those
# as comment habits.
def regex_start?(tokens: List[Tokens.Token], ahead: String, offset: Int) -> Bool
  if ahead == "/" or ahead == "*"
    return false
  elsif tokens.size == 0
    return true
  end

  last = tokens[tokens.size - 1]
  return false if (last.kind == "divide" or last.kind == "multiply") and last.span.stop.offset == offset

  !ENDS_EXPRESSION.include?(last.kind)
end

# A regex literal `/body/flags` from its opening slash. The body is the pattern as written: a backslash is read with
# the character after it (so `\/` does not end the body), and nothing is unescaped. A line break, the end of the text
# or a `#{` in the body is an error, as is a flag other than `i` and `m` or a flag written twice.
def scan_regex(input: Input, first: Int, line: Int, line_start: Int) -> Diag.Outcome[Tokens.Token]
  chars = input.chars
  start = Source.position(first, line, line_start)
  index = first + 1
  # The offset of the `[` of an open class, or -1. A `]` first in a class (after `[` or `[^`) is literal text.
  class_start = -1
  while chars[index] != "/"
    char = chars[index]
    if LINE_ENDS.include?(char) or (char == "\\" and LINE_ENDS.include?(chars[index + 1]))
      return Diag.Outcome.Failed(unterminated_regex(start, Source.position(index, line, line_start)))
    elsif char == "#" and chars[index + 1] == "{"
      return Diag.Outcome.Failed(regex_interpolation(input, index, line, line_start))
    elsif char == "\\"
      index += 2
    else
      if char == "[" and class_start < 0
        class_start = index
      elsif char == "]" and class_start >= 0 and !class_head?(chars, class_start, index)
        class_start = -1
      end

      index += 1
    end
  end

  if class_start >= 0
    # The / ends the literal inside a class, which can never be a valid pattern: say how to write the slash.
    return Diag.Outcome.Failed(slash_in_class(start, Source.position(index + 1, line, line_start)))
  end

  body = input.text.slice(first + 1, index - first - 1)
  stop = index + 1
  flags = ""
  while NAME_CHARS.include?(chars[stop])
    flag = chars[stop]
    if !REGEX_FLAGS.include?(flag) or flags.include?(flag)
      return Diag.Outcome.Failed(regex_flag(flag, Source.position(stop, line, line_start)))
    end

    flags = flags + flag
    stop += 1
  end

  Diag.Outcome.Done(
    Tokens.Token(
      kind: "regex",
      lexeme: input.text.slice(first, stop - first),
      value: Tokens.Value.Text(body),
      span: span(start, Source.position(stop, line, line_start)),
    ),
  )
end

# Whether the `]` at index is the first character of the class that opens at class_start, so literal text.
def class_head?(chars: List[String], class_start: Int, index: Int) -> Bool
  index == class_start + 1 or (index == class_start + 2 and chars[class_start + 1] == "^")
end

def slash_in_class(start: Source.Position, stop: Source.Position) -> Diag.Diagnostic
  Diag.fail(
    "LEX-UNTERMINATED-REGEX",
    "a / inside [...] ends the regex literal",
    span(start, stop),
    Diag.Help.Hint("write a slash in a class with a backslash, as in [\\/]"),
  )
end

def unterminated_regex(start: Source.Position, stop: Source.Position) -> Diag.Diagnostic
  Diag.fail(
    "LEX-UNTERMINATED-REGEX",
    "unterminated regex literal",
    span(start, stop),
    Diag.Help.Hint(
      "end the pattern with / on the same line; a / that starts a line, or follows an operator, starts a regex, so " +
      "for a division put the / at the end of the line before, or wrap the expression in parentheses",
    ),
  )
end

def regex_interpolation(input: Input, index: Int, line: Int, line_start: Int) -> Diag.Diagnostic
  Diag.fail(
    "LEX-REGEX-INTERPOLATION",
    "a regex literal cannot interpolate",
    span(Source.position(index, line, line_start), Source.position(index + 2, line, line_start)),
    Diag.Help.Hint("build a pattern at run time with Regex.compile(text); write \\\#{ to match the text \#{"),
  )
end

def regex_flag(flag: String, at: Source.Position) -> Diag.Diagnostic
  stop = Source.Position(offset: at.offset + 1, line: at.line, column: at.column + 1)
  Diag.fail(
    "LEX-REGEX-FLAG",
    "unknown or repeated regex flag \"#{flag}\"",
    span(at, stop),
    Diag.Help.Hint("a regex literal takes the flags i (ignore case) and m (. matches a newline), each once"),
  )
end

def lone_carriage_return(at: Source.Position) -> Diag.Diagnostic
  Diag.fail("LEX-UNEXPECTED-CHAR", "unexpected carriage return", span(at, at), Diag.Help.NoHelp)
end

def unterminated_heredoc(opener: Source.Span, name: String) -> Diag.Diagnostic
  Diag.fail(
    "LEX-UNTERMINATED-HEREDOC",
    "unterminated heredoc",
    opener,
    Diag.Help.Hint("end the heredoc with a line that holds only #{name}, as in <<~#{name}"),
  )
end

# A tab in the leading whitespace of a body line or of the end line, at the tab.
def heredoc_indent(at: Source.Position) -> Diag.Diagnostic
  stop = Source.Position(offset: at.offset + 1, line: at.line, column: at.column + 1)
  Diag.fail(
    "LEX-HEREDOC-INDENT",
    "a tab in the indentation of a heredoc",
    span(at, stop),
    Diag.Help.Hint(
      "indent the lines of a heredoc with spaces: the width of a tab is not fixed, so the text left would be unclear",
    ),
  )
end

def heredoc_one_line(opener: Source.Span) -> Diag.Diagnostic
  Diag.fail(
    "LEX-HEREDOC-ONE-LINE",
    "a heredoc needs two or more lines of text",
    opener,
    Diag.Help.Hint(
      "write one line of text as a string literal, such as \"text\\n\"; a heredoc is for two lines or more",
    ),
  )
end

# `<<NAME`, `<<-NAME`: only the squiggly form exists.
def heredoc_form(at: Source.Span) -> Diag.Diagnostic
  Diag.fail(
    "LEX-UNEXPECTED-CHAR",
    "only the squiggly heredoc <<~NAME exists",
    at,
    Diag.Help.Hint(
      "write <<~NAME, the text on the lines below it and a line that holds only NAME; \\# writes a # that starts " +
      "no interpolation",
    ),
  )
end

# `<<~` that no capital name follows: `<<~text`, `<<~'TEXT'`.
def heredoc_name(at: Source.Span) -> Diag.Diagnostic
  Diag.fail(
    "LEX-UNEXPECTED-CHAR",
    "a heredoc name is written in capitals",
    at,
    Diag.Help.Hint(
      "write <<~TEXT: the name is capitals, digits and _, and starts with a capital; there is no quoted form",
    ),
  )
end

# A `##` doc block starting at `from`: one line per `##`, and the block goes on
# while the next line (after blanks) starts with `##` again. `next` tells the
# parser what follows the block (blank line, comment, code or end of file).
def scan_doc(input: Input, from: Int, line: Int, line_start: Int) -> DocScan
  chars = input.chars
  size = input.size
  lines: List[String] = []
  index = from
  current_line = line
  current_start = line_start
  collecting = true
  while collecting
    index += 2
    if index < size and chars[index] == " "
      index += 1
    end

    text_start = index
    index = line_end(input, index, current_line, current_start)
    lines = lines.push(input.text.slice(text_start, index - text_start))
    following = next_line_start(chars, size, index)
    if following >= 0 and doc_marker?(chars, size, skip_blanks(chars, size, following))
      current_line += 1
      current_start = following
      index = skip_blanks(chars, size, following)
    else
      collecting = false
    end
  end

  DocScan(
    stop: index,
    line: current_line,
    line_start: current_start,
    text: lines.join("\n"),
    next: line_after_doc(chars, size, index),
  )
end

def block_head?(tokens: List[Tokens.Token], head_at: Int) -> Bool
  head_at < tokens.size and BLOCK_HEADS.include?(tokens[head_at].kind)
end

# True for a type name in an annotation (`-> Void`, `a: Int`), not a value such as `Color.Red`: a leading dot after a
# def or struct line is then the stray dot of a block, not a continuation.
def ends_in_type?(tokens: List[Tokens.Token]) -> Bool
  size = tokens.size
  return false if size < 2 or tokens[size - 1].kind != "type-name"

  before = tokens[size - 2].kind
  before == "arrow" or before == "colon"
end

# Whether the first line that is not a plain `#` comment line starts, after its indentation, with a dot and a name
# (`.map`, `.with(`, `&.name`), not `..`, `...` or a number, or with `|>`. A blank line stops the look-ahead (it ends
# the statement) and so does a `##` doc line. `from` is the start of the line after a line break.
def continuation_follows?(chars: List[String], from: Int) -> Bool
  index = from
  while true
    while blank?(chars[index])
      index += 1
    end

    char = chars[index]
    return NAME_STARTS.include?(chars[index + 1]) if char == "."
    return chars[index + 1] == "." and NAME_STARTS.include?(chars[index + 2]) if char == "&"
    return chars[index + 1] == ">" if char == "|"

    return false if char != "#" or chars[index + 1] == "#"

    index = skip_until(chars, index, LINE_ENDS)
    if chars[index] == "\r"
      index += 1
    end

    return false if chars[index] != "\n"

    index += 1
  end

  false
end

def ends_with_newline?(tokens: List[Tokens.Token]) -> Bool = tokens.size > 0 and tokens[tokens.size - 1].kind == "NL"

# A `do` at `stop` that ends its line: only blanks, then a line break, a comment or the end of the text follow it.
def head_do?(chars: List[String], stop: Int) -> Bool
  at = stop
  while chars[at] == " " or chars[at] == "\t"
    at += 1
  end

  char = chars[at]
  char == "\n" or char == "\r" or char == "#" or char == ""
end

# An `if` or `while` after an expression or a bare `return` is a modifier (`return x if c`) or a case guard
# (`Some(x) if x > 0 ->`): it has no `end`, so it opens no block frame. A stray frame let the `end` of an enclosing
# `do` pop it instead, and left that `do` frame over the `[`, `(` or `{` that its closing bracket needs.
def modifier?(tokens: List[Tokens.Token], word: String) -> Bool
  return false if (word != "if" and word != "while") or tokens.size == 0

  last = tokens[tokens.size - 1].kind
  last == "return" or ENDS_EXPRESSION.include?(last)
end

def in_interpolation?(delimiters: List[Frame]) -> Bool
  delimiters.size > 0 and delimiters[delimiters.size - 1].kind == "#"
end

def statement_level?(delimiters: List[Frame]) -> Bool
  delimiters.size == 0 or delimiters[delimiters.size - 1].kind == "kw"
end

# The stack index of the innermost `#` frame, or -1. O(1): the top frame
# already knows it.
def innermost_interpolation(delimiters: List[Frame]) -> Int
  return -1 if delimiters.size == 0

  delimiters[delimiters.size - 1].inside
end

# The stack index of the innermost frame that is not a block, or -1. Walks the
# stack, so only `finish` calls it, once per text.
def innermost_bracket(delimiters: List[Frame]) -> Int
  index = delimiters.size - 1
  while index >= 0
    return index if delimiters[index].kind != "kw"

    index -= 1
  end

  -1
end

# Pushes a frame. The new frame is its own innermost `#` frame when it is one,
# otherwise it inherits the one below.
def open_frame(delimiters: List[Frame], kind: String, start: Source.Position) -> List[Frame]
  inside = innermost_interpolation(delimiters)
  if kind == "#"
    inside = delimiters.size
  end

  delimiters.push(Frame(kind: kind, start: start, inside: inside))
end

def pop(delimiters: List[Frame]) -> List[Frame] = delimiters.take(delimiters.size - 1)

# Whether a `->` after a token of kind `before` starts a lambda.
def lambda_after?(before: String) -> Bool = !ENDS_EXPRESSION.include?(before) and before != "if"

# The last frame of a stack of `depth` frames, or ROOT.
def frame_on_top(delimiters: List[Frame], depth: Int) -> Frame
  return ROOT if depth == 0

  delimiters[depth - 1]
end

def unclosed(frame: Frame, here: Source.Position) -> Diag.Diagnostic
  return unterminated(frame.start, here) if frame.kind == "#"

  help = Diag.Help.NoHelp
  opener = frame.kind
  if frame.kind == "{"
    help = Diag.Help.Hint(
      "add the missing \"}\" of a map literal; if \"{\" was meant to open a do block, remove it: " +
      "a do block ends with \"end\"",
    )
  elsif frame.kind == LAMBDA_BODY
    opener = "{"
    help = Diag.Help.Hint("add the missing \"}\" that ends the lambda")
  elsif frame.kind == BRACE_BLOCK
    opener = "{"
    help = Diag.Help.Hint("add the missing \"}\" that ends the block")
  end

  Diag.fail("LEX-UNCLOSED-DELIMITER", "unclosed #{opener} delimiter", span(frame.start, here), help)
end

def blank?(char: String) -> Bool = char == " " or char == "\t"

def newline?(char: String) -> Bool = char == "\n" or char == "\r"

# The character at `index`, or "" past the end of the text.
def at(chars: List[String], size: Int, index: Int) -> String
  return chars[index] if index < size

  ""
end

def skip_blanks(chars: List[String], size: Int, from: Int) -> Int
  index = from
  while index < size and blank?(chars[index])
    index += 1
  end

  index
end

# Index of the first character from `from` that is not in `members` (`size` at
# the latest: the sentinel is in no set). A while loop on purpose: the
# tail-recursive form measured 2-4% slower.
def skip_in(chars: List[String], from: Int, members: Set[String]) -> Int
  index = from
  while members.include?(chars[index])
    index += 1
  end

  index
end

# Index of the first character from `from` that is in `stops` (`size` at the
# latest: the stop sets hold the sentinel "").
def skip_until(chars: List[String], from: Int, stops: Set[String]) -> Int
  index = from
  while !stops.include?(chars[index])
    index += 1
  end

  index
end

def only_blanks?(chars: List[String], from: Int, stop: Int) -> Bool
  index = from
  while index < stop
    return false if !blank?(chars[index])

    index += 1
  end

  true
end

def doc_marker?(chars: List[String], size: Int, index: Int) -> Bool
  index + 1 < size and chars[index] == "#" and chars[index + 1] == "#"
end

def next_line_start(chars: List[String], size: Int, index: Int) -> Int
  return -1 if index >= size

  return index + 1 if chars[index] == "\n"

  return index + 2 if chars[index] == "\r" and at(chars, size, index + 1) == "\n"

  -1
end

def line_after_doc(chars: List[String], size: Int, index: Int) -> String
  following = next_line_start(chars, size, index)
  return "eof" if following < 0

  found = skip_blanks(chars, size, following)
  return "eof" if found >= size

  return "blank" if newline?(chars[found])

  return "comment" if chars[found] == "#"

  "code"
end

def span(start: Source.Position, stop: Source.Position) -> Source.Span = Source.Span(start: start, stop: stop)

def token(
  text: String,
  kind: String,
  value: Tokens.Value,
  start: Source.Position,
  stop: Source.Position,
) -> Tokens.Token
  Tokens.Token(
    kind: kind,
    lexeme: text.slice(start.offset, stop.offset - start.offset),
    value: value,
    span: span(start, stop),
  )
end

def unterminated(start: Source.Position, stop: Source.Position) -> Diag.Diagnostic
  Diag.fail("LEX-UNTERMINATED-STRING", "unterminated string", span(start, stop), Diag.Help.NoHelp)
end

# Where the digits of an exponent start when an `e` or `E` at `index` begins one (`e5`, `E-5`, `e+5`), else -1.
def exponent_start(chars: List[String], index: Int) -> Int
  return -1 if chars[index] != "e" and chars[index] != "E"

  digits = index + 1
  if chars[digits] == "+" or chars[digits] == "-"
    digits += 1
  end

  return digits if DIGITS.include?(chars[digits])

  -1
end

def invalid_separator?(chars: List[String], from: Int, stop: Int) -> Bool
  index = from
  while index < stop
    char = chars[index]
    if char == "_"
      following = at(chars, stop, index + 1)
      return true if !DIGITS.include?(following)
    elsif char == "." and at(chars, stop, index + 1) == "_"
      return true
    end

    index += 1
  end

  false
end

def strip_zeros(digits: String) -> String
  start = 0
  while start < digits.length - 1 and digits.slice(start, 1) == "0"
    start += 1
  end

  digits.slice(start, digits.length - start)
end

def integer_value(digits: String) -> Tokens.Value
  parsed = digits.to_i
  return Tokens.Value.Whole(parsed.unwrap!) if parsed.ok?

  Tokens.Value.Huge(strip_zeros(digits))
end

# The value of the digits of a radix literal: a Whole when it fits an Int, else the Huge of its decimal digits, the
# value a decimal literal gives, so the range check and the least Int (`-0x8000_0000_0000_0000`) work the same way. A
# literal with more significant digits than RADIX_EXACT_DIGITS is the Huge of its prefix and those digits (`0x1ff...`):
# still out of range, still distinct from every other literal for the duplicate case arms, and found without the
# decimal conversion, whose cost grows with the square of the length.
def radix_value(digits: List[Int], base: Int, prefix: String) -> Tokens.Value
  value = 0
  for digit in digits
    if value > (INT_MAX - digit) / base
      significant = digits.drop_while do |d: Int| d == 0 end
      if significant.size > RADIX_EXACT_DIGITS[base]
        shown = significant.map do |d: Int| HEX_DIGITS.slice(d, 1) end
        return Tokens.Value.Huge(prefix + shown.join(""))
      end

      return Tokens.Value.Huge(decimal_text(significant, base))
    end

    value = value * base + digit
  end

  Tokens.Value.Whole(value)
end

# The decimal digits of a number given by its digits in another base: a little-endian list of decimal digits is
# multiplied by the base and added to, once per digit. Only a literal outside the Int range comes here, and it has a
# digit that is not 0, so the text has no leading zero.
def decimal_text(digits: List[Int], base: Int) -> String
  decimal: List[Int] = []
  for digit in digits
    grown: List[Int] = []
    carry = digit
    for place in decimal
      sum = place * base + carry
      grown = grown.push(sum % 10)
      carry = sum / 10
    end

    while carry > 0
      grown = grown.push(carry % 10)
      carry = carry / 10
    end

    decimal = grown
  end

  places = decimal.reverse.map do |place: Int| place.to_s end
  places.join("")
end

def unexpected_character(character: String, start: Source.Position, stop: Source.Position) -> Diag.Diagnostic
  code = String.code(character)
  message = "unexpected character #{Unicode.written(code)}"
  if Unicode.graphic?(code)
    message = "unexpected character \"#{character}\""
  end

  help = Diag.Help.NoHelp
  if code == 59
    help = Diag.Help.Hint("Agentica has no semicolons; end the statement with a newline")
  elsif code == 39 or code == 96
    help = Diag.Help.Hint(
      "strings use double quotes: \"abc\"; there is no char type, a character is a one-character String such as \"+\"",
    )
  end

  Diag.fail("LEX-UNEXPECTED-CHAR", message, span(start, stop), help)
end
