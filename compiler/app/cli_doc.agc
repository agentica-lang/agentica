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
import QueryOptions from "../query/query_options"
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

    return site(settings, rest, as_json)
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

# The module whose page would be the index (docs/doc_site.agc).
INDEX_MODULE = "index.agc"

# The folders of tests, BDD specs and test data, whose modules are no API.
SKIPPED = ["test", "tests", "specs", "fixtures"]

# `doc DIR [-o OUT]`: the pages of every module under DIR but the tests (`*_test.agc`, and the folders of SKIPPED).
# Every module is read and parsed first: the first lexer or parser problem is the answer, and nothing is written, not
# even OUT. An OUT that holds modules of DIR (DIR itself, or a folder of its sources) is refused, as is a module
# `index.agc` at the top of DIR, whose page would be the index. `--json` in front gives `{out, pages}`.
def site(settings: Env.Settings, words: List[String], as_json: Bool) -> Reply.Answer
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
      return refused("#{out} is a file, not a folder") if workspace.file_exists.call(out)

      base = workspace.real_path.call(folder)
      return refused("cannot read the folder #{folder}") if !base.ok?

      existing = ""
      if workspace.directory_exists.call(out)
        existing = workspace.real_path.call(out).unwrap_or("")
      end

      sources: List[DocSite.Source] = []
      for root in roots
        if existing != "" and Paths.inside?(existing, root.key)
          return refused("#{out} holds modules of #{folder}: write the pages to another folder")
        end

        relative = relative_path(base.unwrap!, root.key)
        next if relative == "" or skipped?(relative)
        return refused("#{root.typed} would have the page of the index: rename it") if relative == INDEX_MODULE

        case QueryFiles.read(settings, root.typed, false)
          SourceFile.Read.Unreadable(_) -> return refused("cannot read #{root.typed}")
          SourceFile.Read.Invalid(at) ->
            return Reply.Answer.Rejected(Front.stage_problem(root.typed, SourceFile.invalid_utf8(at)))
          SourceFile.Read.Text(text) ->
            case source_of(settings, root.typed, relative, text)
              Diag.Outcome.Failed(problem) -> return Reply.Answer.Rejected(Front.stage_problem(root.typed, problem))
              Diag.Outcome.Done(source) -> sources = sources.push(source)
            end
        end
      end

      return refused("no module to document under #{folder}: only tests") if sources.size == 0

      made = made_folder(workspace, out)
      return failed_write(out, made.message) if !made.ok?

      target = workspace.real_path.call(out)
      return failed_write(out, "its path cannot be resolved") if !target.ok?

      pages = DocSite.pages(sources, readme_of(workspace, folder), DocSite.relative(target.unwrap!, base.unwrap!))
      for page in pages
        written = written_page(workspace, out, page)
        return failed_write(Paths.join(out, page.path), written.message) if !written.ok?
      end

      Reply.Answer.Printed(Reply.printed(wrote_text(out, pages.size, as_json)))
  end
end

def wrote_text(out: String, count: Int, as_json: Bool) -> String
  return "wrote #{count} pages to #{out}\n" if !as_json

  "#{JSON.encode(JSON.object({"out": JSON.from(out), "pages": JSON.from(count)}))}\n"
end

# QUERY-USAGE, exit 2, which `--json` in front prints as JSON.
def refused(message: String) -> Reply.Answer = Reply.Answer.Rejected(QueryOptions.refusal(message, USAGE))

# The path of the file `key` from the folder `base`, both canonical, with "/" between its parts; "" when the file is
# not under the folder.
def relative_path(base: String, key: String) -> String
  return "" if !Paths.inside?(base, key)

  Paths.path_parts(key).drop(Paths.path_parts(base).size).join("/")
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

def readme_of(workspace: Workspace.Workspace, folder: String) -> Optional[String]
  case workspace.read_text.call(Paths.join(folder, README))
    SourceFile.Read.Text(text) -> some(text)
    _ -> none
  end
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
