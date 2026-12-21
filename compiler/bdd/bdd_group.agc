## Compiling the test files of a run together (issue #2361): the files of one folder are linked into one program
## (Linker.link_programs), which is checked and lowered once, and each file gets bytes of its own that hold what it has
## alone (Ir.Root). The bytes run as those of bdd_compile.agc do and differ only in the numbers of the tables. What
## does not fit a group is compiled alone, as every file was.

import Front from "../analysis/front"
import Checker from "../check/checker"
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
import Ast from "../syntax/ast"
import T from "../syntax/types"

## A test file to compile: its path, and what gets the result with the place of the file in the run.
struct Missed
  at: Int
  path: String
  plan: BytecodeCache.Plan
end

## Compiles the files that a group fits and hands the bytes of each to `done` with its `at`. The result is the other
## files, for the caller to compile alone. A group only ever gives a program: any problem is left to the compile alone,
## which gives the diagnostic.
def compile(files: List[Missed], settings: Env.Settings, done: Fn[Int, Bytes, Result[Void]]) -> Result[List[Missed]]
  folders: Map[String, List[Missed]] = {}
  for file in files
    folder = Paths.directory_of(real_path(settings, file.path))
    folders = folders.put(folder, folders.get(folder, []).push(file))
  end

  written: Set[Int] = Set.new([])
  for folder in folders.keys
    written = written.union(try compile_folder(folders[folder], settings, done))
  end

  ok(files.select do |file: Missed| !written.include?(file.at) end)
end

private

# A group holds at most SPREAD times the text that each of its files reaches, and SMALL bytes more: every file of the
# group has the tables of the whole of it, which its test process loads.
SPREAD = 2
SMALL = 16_384

# How many times a group is checked: the roots that reach a file with a problem are taken out for the next, and then
# those that reach a file with a call of a Native builtin.
PASSES = 3

# Files that linked together: each by the key of its module, the program, the keys that each root reaches, and the
# modules by key.
struct Linked
  files: Map[String, Missed]
  program: Linker.Linked
  reached: Map[String, List[String]]
  modules: Map[String, Linker.LinkedModule]
end

# The roots of a group, the keys of their modules and the size of the text of those.
struct Group
  roots: List[String]
  modules: Set[String]
  size: Int
end

# The files of one folder in groups. The result is the places of the files written.
def compile_folder(files: List[Missed], settings: Env.Settings, done: Fn[Int, Bytes, Result[Void]]) -> Result[Set[Int]]
  written: Set[Int] = Set.new([])
  case link(files, settings)
    some(folder) ->
      for group in groups(folder)
        if group.roots.size == folder.program.roots.size
          written = written.union(try compile_group(folder, group.roots, settings, done))
        elsif group.roots.size > 1
          # Linked again, so that its tables have no place for the nodes of the other files.
          case link(group.roots.map do |root: String| folder.files[root] end, settings)
            some(linked) if fitting(linked).size == group.roots.size ->
              written = written.union(try compile_group(linked, group.roots, settings, done))
            _ -> next
          end
        end
      end

    none -> written = written
  end

  ok(written)
end

# The files that link, or `none` when fewer than two do. Of two links to one file only one is here.
def link(files: List[Missed], settings: Env.Settings) -> Optional[Linked]
  by_key: Map[String, Missed] = {}
  for file in files
    by_key = by_key.put(real_path(settings, file.path), file)
  end

  return none if by_key.size < 2

  paths = by_key.values.map do |file: Missed| file.path end
  programs = Linker.link_programs(paths, settings, Modules.no_parses())
  return none if programs.linked.none?

  program = programs.linked.unwrap!
  return none if program.roots.size < 2

  modules: Map[String, Linker.LinkedModule] = {}
  for module in program.modules
    modules = modules.put(module.key, module)
  end

  some(Linked(files: by_key, program: program, reached: programs.reached, modules: modules))
end

# The roots that may share a program: those with a `main` that reach no module that `apart?` keeps out, and whose
# modules were read as they are alone. A test file that another file imports was read as a test file or as a module,
# whichever came first, even when the importer then did not link.
def fitting(folder: Linked) -> List[String]
  folder.program.roots.select do |root: String|
    (
      folder.modules[root].declarations.any?(&main?) and
      folder.reached[root].all? do |key: String|
        folder.modules[key].tested == (key == root) and !apart?(folder.modules[key])
      end
    )
  end
end

# Whether a module keeps the roots that reach it out of a group, because it changes what the VM does with the whole
# program: --deny-native refuses one with native code (`native_files` finds the rest of it), and the loader refuses one
# that calls a host module it does not have.
def apart?(module: Linker.LinkedModule) -> Bool = module.host or module.declarations.any?(&extern?)

def main?(decl: Ast.Decl) -> Bool
  case decl
    Ast.Decl.Function(node) -> T.display_name(node.name) == "main"
    _ -> false
  end
end

def extern?(decl: Ast.Decl) -> Bool
  case decl
    Ast.Decl.Function(node) -> node.native.some?
    _ -> false
  end
end

# The roots in groups, each in the first that stays within the limit with it, from the one that reaches most.
def groups(folder: Linked) -> List[Group]
  sizes: Map[String, Int] = {}
  for key in folder.modules.keys
    sizes = sizes.put(key, folder.modules[key].text.bytesize)
  end

  whole: Map[String, Int] = {}
  roots = fitting(folder)
  for root in roots
    whole = whole.put(root, folder.reached[root].map { |key: String| sizes[key] }.sum)
  end

  found: List[Group] = []
  largest_first = roots.sort_by do |root: String| -whole[root] end
  for root in largest_first
    keys = folder.reached[root]
    place = -1
    added = 0
    at = 0
    # The roots come from the largest, so the limit of a group is the one of its last.
    while at < found.size and place < 0
      room = whole[root] * SPREAD + SMALL - found[at].size
      if room >= 0
        added = keys.map { |key: String| added_size(found[at], sizes, key) }.sum
        if added <= room
          place = at
        end
      end

      at += 1
    end

    if place < 0
      found = found.push(Group(roots: [root], modules: Set.new(keys), size: whole[root]))
    else
      group = found[place]
      modules = group.modules.union(Set.new(keys))
      found = found.set(place, Group(roots: group.roots.push(root), modules: modules, size: group.size + added))
    end
  end

  found
end

def added_size(group: Group, sizes: Map[String, Int], key: String) -> Int
  return 0 if group.modules.include?(key)

  sizes[key]
end

# Checks and lowers the roots once and writes their files. The result is the places of the files written.
def compile_group(
  group: Linked,
  roots: List[String],
  settings: Env.Settings,
  done: Fn[Int, Bytes, Result[Void]],
) -> Result[Set[Int]]
  left = roots
  before: List[String] = []
  for _ in 0...PASSES
    # Fewer than two roots share nothing, and the same roots as before would fail the same way.
    return ok(Set.new([])) if left.size < 2 or left == before

    before = left
    linked = slice(group, left)
    case Front.check_linked(linked, settings)
      Front.Outcome.Rejected(problem) -> left = without(group, left, broken_files(linked, settings).add(problem.file))

      Front.Outcome.Done(front) ->
        case Lowering.lower_roots(linked, front.checked, group.reached)
          Lowering.Lowered.Failed(_) -> return ok(Set.new([]))
          Lowering.Lowered.Done(program) ->
            native = native_files(program)
            return write(group, program, settings, done) if native.empty?

            left = without(group, left, native)
        end
    end
  end

  ok(Set.new([]))
end

# The roots that reach none of `files`.
def without(group: Linked, roots: List[String], files: Set[String]) -> List[String]
  roots.select do |root: String|
    !group.reached[root].any? do |key: String| files.include?(group.modules[key].file) end
  end
end

# The files with a function that calls a Native builtin. The table of the builtins is one for the whole group, and
# --deny-native refuses a program for a name in it (vm/loader.c).
def native_files(program: Ir.Program) -> Set[String]
  calling = program.functions.select do |function: Ir.Function| function.body.any?(&native?) end
  Set.new(calling.map do |function: Ir.Function| program.sources[function.file].file end)
end

def native?(instr: Ir.Instr) -> Bool = instr.op == "call-builtin" and instr.name.start_with?("Native.")

# The files with a problem in the body of a function, all found in one check.
def broken_files(linked: Linker.Linked, settings: Env.Settings) -> Set[String]
  case Checker.check_recovering(linked, settings)
    Checker.Recovering.Done(found) -> Set.new(found.problems.map do |problem: Problems.Problem| problem.file end)
    Checker.Recovering.Failed(problem) -> Set.new([problem.file])
  end
end

# The program of `roots` alone, its modules in the order that the first root links them, then the next.
def slice(group: Linked, roots: List[String]) -> Linker.Linked
  keys = roots.flat_map do |root: String| group.reached[root] end
  group.program.with(
    root: group.modules[roots[0]].parsed,
    modules: keys.uniq.map do |key: String| group.modules[key] end,
    roots: roots,
  )
end

# Writes the file of each root that the lowering gave.
def write(
  group: Linked,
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
            own = group.reached[key].map do |name: String| group.modules[name] end
            BytecodeStore.store(group.files[key].plan, settings, own, bytes)
            try done.call(group.files[key].at, bytes)
            written = written.add(group.files[key].at)
        end
      end
  end

  ok(written)
end

def real_path(settings: Env.Settings, path: String) -> String = settings.workspace.real_path.call(path).unwrap_or(path)
