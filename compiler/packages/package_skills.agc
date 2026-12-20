import Paths from "../modules/import_path"
import Failure from "../modules/link_failure"
import Workspace from "../modules/workspace"
import Lock from "lock"
import PackageHash from "package_hash"
import PackageImport from "package_import"

USAGE = "agentica skills [NAME[/SKILL] [FILE]] [--json]"

struct Skill
  selector: String
  description: String
end

struct Package
  name: String
  version: String
  skills: List[Skill]
  modules: List[String]
  file: String
  text: String
end

def query(workspace: Workspace.Workspace, scope: PackageImport.Scope, words: List[String]) -> Result[List[Package]]
  target = ""
  if words.size > 0
    target = words[0]
  end

  selected: Map[String, Lock.Locked] = {}
  for locked in scope.lock.packages
    name = locked.name
    next if Lock.root?(locked)
    next if !scope.direct.include?(name) and !scope.direct.include?(Lock.namespace(name))

    if target == "" or target == name or target.start_with?("#{name}/")
      selected = selected.put(name, locked)
    end
  end

  return error(usage("unknown dependency")) if target != "" and selected.size == 0

  packages: List[Package] = []
  for name in selected.keys.sort
    locked = selected[name]
    folder = PackageImport.folder_of(scope, locked)
    try check_folder(workspace, scope, locked)

    version = Lock.version_label(locked)
    package = Package(name: name, version: version, skills: [], modules: [], file: "", text: "")
    packages = packages.push(try inspect_package(workspace, folder, package, words))
  end

  ok(packages)
end

private

def check_folder(workspace: Workspace.Workspace, scope: PackageImport.Scope, locked: Lock.Locked) -> Result[Void]
  parent = Paths.directory_of(scope.deps)
  parts = ["deps"].concat(locked.name.split("/"))
  if locked.member
    parent = scope.members.root
    parts = Paths.path_parts(locked.source.subdir)
  elsif Lock.in_place?(locked)
    path = locked.source.path.replace("\\", "/")
    parts = Paths.path_parts(path)
    if path.start_with?("/")
      parent = "/"
    elsif Paths.rooted?(path)
      parent = "#{parts[0]}/"
      parts = parts.drop(1)
    end
  end

  for part in parts
    next if part == "."

    if part == ".."
      parent = Paths.directory_of(parent)
      next
    end

    if !directory?(workspace, parent, part)
      message = "#{locked.name} is not in #{scope.deps}"
      help = "run agentica install to write the packages of the lock to #{scope.deps}"
      if Lock.in_place?(locked)
        message = "cannot read the folder of #{locked.name}"
        help = "restore the folder"
      end

      return error(Failure.fail_file(scope.lock.file, "CHECK-IMPORT-PACKAGE", message, Failure.hint(help)))
    end

    parent = Paths.join(parent, part)
  end

  ok()
end

def directory?(workspace: Workspace.Workspace, parent: String, part: String) -> Bool
  entries = workspace.list_folder.call(parent)
  return false if !entries.ok?

  for entry in entries.unwrap!
    next if entry.name != part

    case entry.kind
      Workspace.EntryKind.Directory -> return true
      _ -> return false
    end
  end

  false
end

def inspect_package(
  workspace: Workspace.Workspace,
  folder: String,
  package: Package,
  words: List[String],
) -> Result[Package]
  files = try paths(folder, PackageHash.skill_files(workspace, folder))
  dirs: List[String] = []
  for path in files
    parts = path.split("/")
    if parts.size == 3 and parts[0] == "skills" and parts[2] == "SKILL.md" and safe?(parts[1])
      dirs = dirs.push(parts[1])
    end
  end

  if words.empty? or (words[0] == package.name and dirs.size > 1)
    summaries: List[Skill] = []
    for dir in dirs.sort
      selector = package.name
      if dirs.size > 1
        selector = "#{package.name}/#{dir}"
      end

      text = try read(workspace, folder, dir, "SKILL.md")
      summaries = summaries.push(Skill(selector: selector, description: description(text)))
    end

    if words.size == 2
      choices = summaries.map do |skill| skill.selector end
      return error(usage("choose a skill from #{choices.join(", ")}"))
    end

    return ok(package.with(skills: summaries))
  end

  if dirs.empty? and words.size == 1 and words[0] == package.name
    sources = try paths(folder, PackageHash.list_files(workspace, folder))
    modules = sources.filter do |path| PackageHash.source_file?(path) end
    return ok(package.with(modules: modules.sort.map do |path| Paths.join(folder, path) end))
  end

  dir = Paths.last_part(words[0])
  if words[0] == package.name and dirs.size == 1
    dir = dirs[0]
  elsif words[0] != "#{package.name}/#{dir}" or !dirs.include?(dir)
    return error(usage("unknown skill"))
  end

  file = "SKILL.md"
  if words.size == 2
    file = words[1]
  end

  if !safe?(file) or !PackageHash.markdown?(file) or !files.include?("skills/#{dir}/#{file}")
    return error(usage("expected a Markdown file inside the skill folder"))
  end

  text = try read(workspace, folder, dir, file)
  ok(package.with(file: file, text: text))
end

def paths(folder: String, listing: PackageHash.Listing) -> Result[List[String]]
  case listing
    PackageHash.Listing.Files(files) -> ok(files)
    PackageHash.Listing.Stopped(PackageHash.Hashed.Link(_)) -> error(link(folder))
    _ -> error(usage("cannot list package files"))
  end
end

def safe?(file: String) -> Bool
  for char in file.chars
    code = String.code(char)
    return false if code < 32 or (code >= 127 and code <= 159)
  end

  for part in file.split("/")
    return false if part.empty? or part.start_with?(".") or part.include?("\\") or part.include?(":")
  end

  true
end

def read(workspace: Workspace.Workspace, folder: String, dir: String, file: String) -> Result[String]
  root = workspace.real_path.call(Paths.join(folder, "skills/#{dir}"))
  path = workspace.real_path.call(Paths.join(folder, "skills/#{dir}/#{file}"))
  if !root.ok? or !path.ok? or !Paths.inside?(root.unwrap!, path.unwrap!)
    return error(usage("cannot resolve the skill file"))
  end

  bytes = workspace.read_prefix.call(path.unwrap!, PackageHash.MAX_FILE_BYTES + 1)
  if !bytes.ok? or bytes.unwrap!.size > PackageHash.MAX_FILE_BYTES
    return error(usage("cannot read the skill file within the package size limit"))
  end

  text = String.from_bytes(bytes.unwrap!)
  return error(usage("the skill file is not UTF-8")) if !text.ok?

  text
end

def description(text: String) -> String
  lines = text.split("\n")
  return "" if lines[0].strip != "---"

  for index in 1...lines.size
    line = lines[index]
    break if line.strip == "---"
    next if !line.start_with?("description:")

    value = line.slice(12, line.length - 12).strip
    if [">", ">-", "|", "|-"].include?(value)
      parts: List[String] = []
      for continuation in lines.drop(index + 1)
        break if !continuation.start_with?(" ")

        parts = parts.push(continuation.strip)
      end

      return parts.join(" ")
    end

    for quote in ["'", "\""]
      if value.length >= 2 and value.start_with?(quote) and value.end_with?(quote)
        return value.slice(1, value.length - 2)
      end
    end

    return value
  end

  ""
end

def usage(message: String) -> String = Failure.fail_file("<arguments>", "QUERY-USAGE", message, Failure.hint(USAGE))

def link(folder: String) -> String
  Failure.fail_file(folder, "PKG-SYMLINK", "symbolic link in package", Failure.hint("use regular files"))
end
