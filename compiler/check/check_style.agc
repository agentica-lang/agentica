## The optional style rules of a project, from `[style]` in agentica.toml (docs/grammar/05b-modules.md):
##
## - CHECK-LINE-TOO-LONG (`max_line_width = N`): no line has more than N characters (Unicode code points), comments
##   and doc comments included. A CR before a line feed is not counted.
## - CHECK-BLANK-LINE-AFTER-END (`blank_line_after_end = true`): a line whose code is only `end` must be followed by an
##   empty line. `agentica fmt` adds those lines (syntax/bare_end.agc has the rule).

import Diag from "../diagnostics/diagnostic"
import Failure from "../diagnostics/problem"
import Linker from "../modules/linker"
import BareEnd from "../syntax/bare_end"
import Lexer from "../syntax/lexer"
import Source from "../syntax/source"
import Tokens from "../syntax/token"

## The first style problem of `linked`, among the files whose project asks for a rule, in program order: in each file a
## line that is too long, else an `end` with no empty line after it (a problem at that `end`, since there is no empty
## line to point at). `none` when every file follows its rules. A file that is known to follow the blank line rule is
## not lexed: the parse noted it (LinkedModule.styled), or its key is in `styled`, from an earlier check of this very
## text (modules/check_cache.agc).
def first_problem(linked: Linker.Linked, styled: Set[String]) -> Optional[Failure.Problem]
  for module in linked.modules
    if module.max_line_width > 0
      wide = line_too_long(module.file, module.text, module.max_line_width)
      return wide if !wide.none?
    end

    if module.blank_line_after_end and !module.styled and !styled.include?(module.key)
      case problem_in(module.file, module.text)
        some(problem) -> return some(problem)
        none -> next
      end
    end
  end

  none
end

## The first line of `text` longer than `width` characters, as CHECK-LINE-TOO-LONG from its first character past the
## width to its end. `none` when every line fits.
def line_too_long(file: String, text: String, width: Int) -> Optional[Failure.Problem]
  offset = 0
  number = 1
  for line in text.split("\n")
    shown = line
    if shown.end_with?("\r")
      shown = shown.slice(0, shown.length - 1)
    end

    if shown.length > width
      start = Source.position(offset + width, number, offset)
      stop = Source.position(offset + shown.length, number, offset)
      message = "this line has #{shown.length} characters, more than the #{width} of max_line_width"
      help = Diag.Help.Hint("break the line, or shorten a name or a string; agentica fmt breaks what it can")
      span = Source.Span(start: start, stop: stop)
      return some(Failure.problem(file, "", "CHECK-LINE-TOO-LONG", message, span, help))
    end

    offset += line.length + 1
    number += 1
  end

  none
end

## Whether `text` has no `end` that the rule refuses, whatever the project of the file asks.
def follows_rule?(file: String, text: String) -> Bool = problem_in(file, text).none?

private

def problem_in(file: String, text: String) -> Optional[Failure.Problem]
  case Lexer.lex(text)
    Diag.Outcome.Done(tokens) ->
      missing_ends = BareEnd.missing_lines(text, tokens)
      return none if missing_ends.size == 0

      some(missing(file, missing_ends[0]))
    # A file that linked lexes again, so this arm does not happen.
    Diag.Outcome.Failed(_) -> none
  end
end

def missing(file: String, token: Tokens.Token) -> Failure.Problem
  Failure.problem(
    file,
    "",
    "CHECK-BLANK-LINE-AFTER-END",
    "this project asks for an empty line after every end",
    token.span,
    Diag.Help.Hint("add an empty line after this end"),
  )
end
