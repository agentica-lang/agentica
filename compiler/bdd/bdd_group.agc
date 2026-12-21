## Compiling the test files of a run together (issue #2361): the files of one folder are linked into one program
## (Linker.link_programs), which is checked and lowered once, and each file gets bytes of its own that hold what it has
## alone (Ir.Root). The bytes run as those of bdd_compile.agc do and differ only in the numbers of the tables. What
## does not fit a group is compiled alone, as every file was: a file that is alone in its folder, one that uses native
## code, one that imports another test file, and one that reaches a file with a problem.

import Front from "../analysis/front"
import Problems from "../diagnostics/problem"
import Writer from "../bytecode/bytecode_writer"
import BytecodeCache from "../io/bytecode_cache"
import BytecodeStore from "../io/bytecode_store"
import Ir from "../lower/ir"
import Lowering from "../lower/lowering"
import Paths from "../modules/import_path"
import Env from "../modules/link_env"
import Linker from "../modules/linker"
import Modules from "../modules/modules"

## A test file to compile: its path, and what gets the result with the place of the file in the run.
struct Missed
  at: Int
  path: String
  plan: BytecodeCache.Plan
end

## The files that no group fits, for the caller to compile alone, and the problem of each file that does not link, by
## its `at`.
struct Left
  files: List[Missed]
  problems: Map[Int, Problems.Problem]
end

## Compiles the files that a group fits and hands the bytes of each to `done` with its `at`.
def compile(files: List[Missed], settings: Env.Settings, done: Fn[Int, Bytes, Result[Void]]) -> Result[Left]
  left = Left(files: [], problems: {})
  folders: Map[String, List[Missed]] = {}
  for file in files
    folder = Paths.directory_of(real_path(settings, file.path))
    folders = folders.put(folder, folders.get(folder, []).push(file))
  end

  for folder in folders.keys
    found = try compile_folder(folders[folder], settings, done)
    left = left.with(files: left.files.concat(found.files))
    for at in found.problems.keys
      left = left.with(problems: left.problems.put(at, found.problems[at]))
    end
  end

  ok(left)
end

private

# A group holds at most this many times the text that each of its files reaches: every file of the group has the tables
# of the whole of it, which its test process loads.
SPREAD = 2

# The files of a folder that linked: each by the key of its module, the program, the keys that each root reaches, and
# the modules by key.
struct Folder
  files: Map[String, Missed]
  linked: Linker.Linked
  reached: Map[String, List[String]]
  modules: Map[String, Linker.LinkedModule]
end

# The roots of a group and the keys of their modules.
struct Group
  roots: List[String]
  modules: Set[String]
end

def compile_folder(files: List[Missed], settings: Env.Settings, done: Fn[Int, Bytes, Result[Void]]) -> Result[Left]
  return ok(Left(files: files, problems: {})) if files.size < 2

  by_path: Map[String, Missed] = {}
  by_key: Map[String, Missed] = {}
  for file in files
    by_path = by_path.put(file.path, file)
    by_key = by_key.put(real_path(settings, file.path), file)
  end

  programs = Linker.link_programs(by_path.keys, settings, Modules.no_parses())
  # The first failure of a root is the one it has alone. A file that cannot be read has a problem of its own.
  problems: Map[Int, Problems.Problem] = {}
  for skipped in programs.skipped
    case Front.read_root(settings.workspace, skipped.root)
      Front.Root.Readable -> problems = problems.put(by_path[skipped.root].at, Front.link_problem(skipped.failure))
      _ -> next
    end
  end

  written: Set[Int] = Set.new([])
  case programs.linked
    some(linked) ->
      folder = Folder(files: by_key, linked: linked, reached: programs.reached, modules: {})
      for module in linked.modules
        folder = folder.with(modules: folder.modules.put(module.key, module))
      end

      fitting = linked.roots.select do |root: String| fits?(folder, root) end
      for group in groups(folder, fitting)
        written = written.union(try compile_group(folder, group, settings, done))
      end

    none -> written = written
  end

  left = files.select do |file: Missed| !written.include?(file.at) and !problems.has_key?(file.at) end
  ok(Left(files: left, problems: problems))
end

# Whether the root may share a program: a test file that it imports is a module there and a root here, and
# --deny-native refuses the whole program.
def fits?(folder: Folder, root: String) -> Bool
  !folder.reached[root].any? do |key: String|
    native?(folder.modules[key]) or (key != root and folder.linked.roots.include?(key))
  end
end

# The roots in groups, each in the first that stays within SPREAD with it, from the one that reaches most.
def groups(folder: Folder, roots: List[String]) -> List[Group]
  found: List[Group] = []
  largest_first = roots.sort_by do |key: String| -text_size(folder, folder.reached[key]) end
  for root in largest_first
    keys = folder.reached[root]
    # The roots come from the largest, so the limit of a group is the one of its last.
    limit = text_size(folder, keys) * SPREAD
    place = found.find_index do |group: Group| text_size(folder, group.modules.union(Set.new(keys)).to_a) <= limit end

    case place
      some(at) ->
        joined = Group(roots: found[at].roots.push(root), modules: found[at].modules.union(Set.new(keys)))
        found = found.set(at, joined)
      none -> found = found.push(Group(roots: [root], modules: Set.new(keys)))
    end
  end

  found
end

def text_size(folder: Folder, keys: List[String]) -> Int
  size = 0
  for key in keys
    size += folder.modules[key].text.bytesize
  end

  size
end

# Checks and lowers the group once and writes its files. The roots that reach a file with a problem are taken out, and
# the rest is checked again. The result is the places of the files written.
def compile_group(
  folder: Folder,
  group: Group,
  settings: Env.Settings,
  done: Fn[Int, Bytes, Result[Void]],
) -> Result[Set[Int]]
  roots = group.roots
  while roots.size > 0
    linked = slice(folder, roots)
    case Front.check_linked(linked, settings)
      Front.Outcome.Rejected(problem) ->
        kept = roots.select do |root: String|
          !folder.reached[root].any? do |key: String| folder.modules[key].file == problem.file end
        end

        return ok(Set.new([])) if kept.size == roots.size

        roots = kept
      Front.Outcome.Done(front) ->
        case Lowering.lower_roots(linked, front.checked, folder.reached)
          Lowering.Lowered.Failed(_) -> return ok(Set.new([]))
          Lowering.Lowered.Done(program) -> return write(folder, program, settings, done)
        end
    end
  end

  ok(Set.new([]))
end

# The program of `roots` alone, its modules in the order that the first root links them, then the next.
def slice(folder: Folder, roots: List[String]) -> Linker.Linked
  keys = roots.flat_map do |root: String| folder.reached[root] end
  folder.linked.with(
    root: folder.modules[roots[0]].parsed,
    modules: keys.uniq.map do |key: String| folder.modules[key] end,
    roots: roots,
  )
end

# Writes the file of each root that the lowering gave.
def write(
  folder: Folder,
  program: Ir.Program,
  settings: Env.Settings,
  done: Fn[Int, Bytes, Result[Void]],
) -> Result[Set[Int]]
  written: Set[Int] = Set.new([])
  case Writer.write_shared(program, settings.version)
    Writer.Sharing.Failed(_) -> return ok(written)
    Writer.Sharing.Done(shared) ->
      for at in 0...program.roots.size
        case Writer.root_file(shared, at)
          Writer.Written.Failed(_) -> next
          Writer.Written.Done(bytes) ->
            key = program.roots[at].key
            own = folder.reached[key].map do |name: String| folder.modules[name] end
            BytecodeStore.store(folder.files[key].plan, settings, own, bytes)
            try done.call(folder.files[key].at, bytes)
            written = written.add(folder.files[key].at)
        end
      end
  end

  ok(written)
end

def real_path(settings: Env.Settings, path: String) -> String = settings.workspace.real_path.call(path).unwrap_or(path)

# Whether a file may use native code, which --deny-native refuses in the whole program.
def native?(module: Linker.LinkedModule) -> Bool = module.text.include?("extern") or module.text.include?("Native.")
