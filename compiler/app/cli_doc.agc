## `agentica doc PATH [--json]`: the exported API of one module with its `##` docs (docs/grammar/04-lexical.md).
## PATH is a source file, read through the Workspace, or a `std/` module name, read from the provider of the
## settings (the copy the binary carries). The module is only lexed and parsed (docs/doc.agc), so it never needs its
## imports. `agentica doc DIR [-o OUT]` writes the Markdown pages of every module under the folder DIR to the folder
## OUT, `doc` by default (docs/doc_site.agc).

import Front from "../analysis/front"
import Diag from "../diagnostics/diagnostic"
import Docs from "../docs/doc"
import DocJson from "../docs/doc_json"
import DocModel from "../docs/doc_model"
import Origins from "../docs/doc_origins"
import DocSite from "../docs/doc_site"
import DocText from "../docs/doc_text"
import Paths from "../modules/import_path"
import Env from "../modules/link_env"
import Workspace from "../modules/workspace"
import QueryFiles from "../query/query_files"
import SymbolPaths from "../query/symbol_paths"
import SourceFile from "../syntax/source_file"
import Reply from "cli_reply"

## Runs `agentica doc` for `words`, the words from `doc` on, in the style `--json` or `--ai` gave in front of it. A
## trailing `--json` asks for the JSON form too, as it does for `help`.
def run(words: List[String], style: String, settings: Env.Settings) -> Reply.Answer
  rest = words.drop(1)
  trailing = rest.size > 0 and rest[rest.size - 1] == "--json"
  as_json = style == "json" or trailing
  if trailing
    rest = rest.take(rest.size - 1)
  end

  # The pages of a folder have no JSON form; a `--json` in front still gives a problem as JSON.
  if rest.size > 0 and settings.workspace.directory_exists.call(rest[0])
    return Reply.Answer.Printed(Reply.failed(2, USAGE)) if trailing

    return site(settings, rest)
  end

  return Reply.Answer.Printed(Reply.failed(2, USAGE)) if rest.size != 1 or rest[0] == ""

  path = rest[0]
  case QueryFiles.read(settings, path, false)
    SourceFile.Read.Unreadable(_) -> Reply.Answer.Printed(Reply.failed(2, "agentica: cannot read #{path}\n"))
    SourceFile.Read.Invalid(at) -> Reply.Answer.Rejected(Front.stage_problem(path, SourceFile.invalid_utf8(at)))
    SourceFile.Read.Text(text) -> documented(settings, path, text, as_json)
  end
end

private

USAGE = "usage: agentica doc PATH [--json]\n       agentica doc DIR [-o OUT]\n"

# The folder the pages go to without -o, the README that starts the index, and the timeout of each file operation.
DEFAULT_OUT = "doc"
README = "README.md"
TIMEOUT_MS = 30000

# The folders of tests, BDD specs and test data, whose modules are no API.
SKIPPED = ["test", "tests", "specs", "fixtures"]

# `doc DIR [-o OUT]`: the pages of every module under DIR but the tests (`*_test.agc`, and the folders of SKIPPED)
# and the files under OUT. The first lexer or parser problem of a module is the answer, and nothing
# is written.
def site(settings: Env.Settings, words: List[String]) -> Reply.Answer
  folder = words[0]
  out = DEFAULT_OUT
  if words.size == 3 and words[1] == "-o" and words[2] != ""
    out = words[2]
  elsif words.size != 1
    return Reply.Answer.Printed(Reply.failed(2, USAGE))
  end

  workspace = settings.workspace
  case SymbolPaths.expand(workspace, [folder], "", USAGE)
    SymbolPaths.Expanded.Refused(problem) -> Reply.Answer.Rejected(problem)
    SymbolPaths.Expanded.Files(roots) ->
      return failed_write(out, "it is not a folder") if workspace.file_exists.call(out)

      made = made_folder(workspace, out)
      return failed_write(out, made.message) if !made.ok?

      base = workspace.real_path.call(folder)
      target = workspace.real_path.call(out)
      return failed_write(out, "its path cannot be resolved") if !base.ok? or !target.ok?

      sources: List[DocSite.Source] = []
      for root in roots
        relative = relative_path(folder, root.typed)
        next if skipped?(relative) or Paths.inside?(target.unwrap!, root.key)

        case QueryFiles.read(settings, root.typed, false)
          SourceFile.Read.Unreadable(_) ->
            return Reply.Answer.Printed(Reply.failed(2, "agentica: cannot read #{root.typed}\n"))
          SourceFile.Read.Invalid(at) ->
            return Reply.Answer.Rejected(Front.stage_problem(root.typed, SourceFile.invalid_utf8(at)))
          SourceFile.Read.Text(text) ->
            case source_of(settings, root.typed, relative, text)
              Diag.Outcome.Failed(problem) -> return Reply.Answer.Rejected(Front.stage_problem(root.typed, problem))
              Diag.Outcome.Done(source) -> sources = sources.push(source)
            end
        end
      end

      back = DocSite.relative(target.unwrap!, base.unwrap!)
      pages = DocSite.pages(sources, readme_of(folder), back)
      for page in pages
        written = written_page(workspace, out, page)
        return failed_write(Paths.join(out, page.path), written.message) if !written.ok?
      end

      Reply.Answer.Printed(Reply.printed("wrote #{pages.size} pages to #{out}\n"))
  end
end

# A file of the walk as a path from `folder`, with "/" between its parts.
def relative_path(folder: String, file: String) -> String
  return file if folder == "."

  prefix = Paths.join(folder, "")
  return file.slice(prefix.length, file.length - prefix.length) if file.start_with?(prefix)

  file
end

def skipped?(relative: String) -> Bool
  relative.end_with?("_test.agc") or Paths.path_parts(relative).any? do |part: String| SKIPPED.include?(part) end
end

def source_of(settings: Env.Settings, file: String, relative: String, text: String) -> Diag.Outcome[DocSite.Source]
  case Docs.parse(text)
    Diag.Outcome.Failed(problem) -> Diag.Outcome.Failed(problem)
    Diag.Outcome.Done(program) ->
      documented = DocModel.of_program(program, text, Origins.of_file(settings, file, program), file)
      imports = DocSite.imports_of(relative, program)
      Diag.Outcome.Done(DocSite.Source(path: relative, module: documented, imports: imports))
  end
end

def readme_of(folder: String) -> Optional[String]
  read = File.read_text(Paths.join(folder, README), TIMEOUT_MS)
  return some(read.unwrap!) if read.ok?

  none
end

# The folder `path` and the folders above it that are missing.
def made_folder(workspace: Workspace.Workspace, path: String) -> Result[Void]
  return ok() if path == "" or workspace.directory_exists.call(path)

  parent = Paths.directory_of(path)
  if parent != "" and parent != path
    try made_folder(workspace, parent)
  end

  Dir.mkdir(path, TIMEOUT_MS)
end

def written_page(workspace: Workspace.Workspace, out: String, page: DocSite.Page) -> Result[Void]
  path = Paths.join(out, page.path)
  try made_folder(workspace, Paths.directory_of(path))
  File.write_text(path, page.text, TIMEOUT_MS)
end

def failed_write(path: String, message: String) -> Reply.Answer
  Reply.Answer.Printed(Reply.failed(2, "agentica: cannot write #{path}: #{message}\n"))
end

def documented(settings: Env.Settings, path: String, text: String, as_json: Bool) -> Reply.Answer
  case Docs.of_file(settings, path, text)
    Diag.Outcome.Failed(problem) -> Reply.Answer.Rejected(Front.stage_problem(path, problem))
    Diag.Outcome.Done(module) ->
      return Reply.Answer.Printed(Reply.printed("#{JSON.encode(DocJson.json(path, module))}\n")) if as_json

      Reply.Answer.Printed(Reply.printed(DocText.text(path, module)))
  end
end
