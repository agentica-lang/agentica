import Env from "../modules/link_env"
import PackageImport from "../packages/package_import"
import Skills from "../packages/package_skills"
import Project from "../packages/project"
import QueryOptions from "../query/query_options"
import Unicode from "../syntax/unicode"
import CliProject from "cli_project"
import Reply from "cli_reply"

def run(settings: Env.Settings, asked: QueryOptions.Query) -> Reply.Answer
  if asked.words.size > 2 or asked.words.include?("")
    return Reply.Answer.Rejected(QueryOptions.refusal("expected a dependency and optional file", Skills.USAGE))
  end

  CliProject.run("plain", settings.workspace) do |dir| answer(settings, asked, dir) end
end

private

def answer(settings: Env.Settings, asked: QueryOptions.Query, dir: String) -> Result[String]
  project = try Project.find(settings.workspace, dir, settings.version)
  case project
    Project.Project.Bare -> return error(CliProject.missing_manifest(dir))
    Project.Project.Declared(_) -> dir
  end

  scope = PackageImport.with_tests(PackageImport.scope_of(project))
  packages = try Skills.query(settings.workspace, scope, asked.words)
  if asked.style == "json"
    result = JSON.object({"version": JSON.from(1), "command": JSON.from("skills"), "packages": JSON.from(packages)})
    return ok("#{printable(JSON.encode(result))}\n")
  end

  lines: List[String] = []
  for package in packages
    label = "#{package.name}@#{package.version}"
    if package.file != ""
      text = package.text.replace("\r\n", "\n")
      return ok(printable("#{label}\n#{text}"))
    elsif package.skills.empty?
      lines = lines.push("#{label}  (no skill)")
      for path in package.modules
        lines = lines.push("  agentica doc #{path}")
      end
    else
      for skill in package.skills
        selector = skill.selector
        if !asked.words.empty?
          selector = "agentica skills #{selector}"
        end

        lines = lines.push("#{label}  #{selector}  #{skill.description}".strip)
      end
    end
  end

  return ok("") if lines.empty?

  ok("#{printable(lines.join("\n"))}\n")
end

def printable(text: String) -> String
  parts: List[String] = []
  for ch in text.chars
    code = String.code(ch)
    if (code < 32 and code != 10 and code != 9) or (code >= 127 and code <= 159)
      parts = parts.push("\\u#{Unicode.hex(code, 4)}")
    else
      parts = parts.push(ch)
    end
  end

  parts.join("")
end
