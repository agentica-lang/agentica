## The rule `blank_line_after_end` over the tokens of a file: a line whose code is only `end` must be followed by an
## empty line. check/check_style.agc reports it, modules/modules.agc notes it while it parses, and format/format.agc
## adds the lines.
##
## It reads the tokens of the file, so an `end` inside a string, a heredoc or a comment is never one. A bare `end` is a
## token with a line break on both sides. The tokens say whether the next line starts with a word that goes on or
## closes a block; the text says whether it is empty, since a comment line and an empty line have no token. Only the
## one line after each `end` is read, so it costs little once the file is lexed.

import Tokens from "token"

## The bare `end` tokens of `text`, lexed into `tokens`, that have no empty line after them, in order. An `end` is bare
## when a line break comes before and after it; a trailing comment is no token, so it does not make it less bare.
def missing_lines(text: String, tokens: List[Tokens.Token]) -> List[Tokens.Token]
  found: List[Tokens.Token] = []
  for index in 1...(tokens.size - 1)
    token = tokens[index]
    if token.kind == "end" and tokens[index - 1].kind == "NL" and tokens[index + 1].kind == "NL"
      if needs_empty_line?(text, tokens, index + 1)
        found = found.push(token)
      end
    end
  end

  found
end

private

# The token kinds a line may start with right after an `end`, with no empty line between: the words that go on with the
# block `end` closed (`else`, `elsif`) or close the next one (`end`), and the closing brackets.
FOLLOWERS = Set.new(["end", "else", "elsif", "right-paren", "right-bracket", "right-brace"])

# Whether the line after the line break at `tokens[at]` must be empty and is not. The end of the file needs nothing. A
# line of spaces and tabs (and the carriage return of a CRLF line break) is empty. Else the line must start with a
# word of FOLLOWERS: the first token after the line breaks is the leftmost one of the next line that has code, and
# only its own line, not the position in the list (a heredoc body puts the tokens of its `#{...}` after the opener's
# line), says whether that line is the next one.
def needs_empty_line?(text: String, tokens: List[Tokens.Token], at: Int) -> Bool
  position = tokens[at].span.stop.offset
  while position < text.length
    char = text.slice(position, 1)
    if char == "\n"
      return false
    elsif char != " " and char != "\t" and char != "\r"
      return !follower?(tokens, at)
    end

    position += 1
  end

  false
end

# Whether the first token after the line breaks from `at` is a FOLLOWERS word on the line right after the `end`'s.
def follower?(tokens: List[Tokens.Token], at: Int) -> Bool
  after = at + 1
  while tokens[after].kind == "NL"
    after += 1
  end

  tokens[after].span.start.line == tokens[at - 1].span.start.line + 1 and FOLLOWERS.include?(tokens[after].kind)
end
