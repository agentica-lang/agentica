import SourceReader from "../io/source_reader"
import Diag from "../diagnostics/diagnostic"
import Ast from "ast"
import AstCopy from "ast_copy"
import Lexer from "lexer"
import Parser from "parser"
import ParseText from "parse_text"
import SourceFile from "source_file"
import Text from "text"

private

# An argument `--first-id=N` sets the first node id of the files after it (the default is 0). The argument
# `--continue` numbers each file from the next free id of the one before it (Ast.next_free_id). An argument
# `--copy=N` prints, for the files after it, a copy of the tree (AstCopy.copy_program) whose ids start at N, and
# then `next-id=` the first id after the copy; it ignores --first-id and --continue.
def main() -> Void
  first_id = 0
  continuing = false
  copy_from: Optional[Int] = none
  for path in System.args()
    if path.start_with?("--first-id=")
      first_id = path.slice(11, path.length - 11).to_i!
      next
    end

    if path.start_with?("--copy=")
      copy_from = some(path.slice(7, path.length - 7).to_i!)
      next
    end

    if path == "--continue"
      continuing = true
      next
    end

    puts("== #{path}")
    case SourceReader.read(path)
      SourceFile.Read.Text(text) ->
        if copy_from.some?
          puts(copied(text, copy_from.unwrap!))
          next
        end

        printed = ParseText.print_from(text, first_id)
        puts(printed.text)
        if continuing
          first_id = printed.next_id
        end

      SourceFile.Read.Invalid(at) -> puts(Text.diagnostic_line(SourceFile.invalid_utf8(at)))
      SourceFile.Read.Unreadable(message) -> puts("!! #{message}")
    end
  end
end

def copied(text: String, first_id: Int) -> String
  case Lexer.lex(text)
    Diag.Outcome.Failed(problem) -> Text.diagnostic_line(problem)
    Diag.Outcome.Done(tokens) ->
      case Parser.parse(tokens, 0)
        Diag.Outcome.Failed(problem) -> Text.diagnostic_line(problem)
        Diag.Outcome.Done(program) ->
          copy = AstCopy.copy_program(program, first_id)
          ParseText.print_program(copy).push("next-id=#{Ast.next_free_id(copy)}").join("\n")
      end
  end
end
