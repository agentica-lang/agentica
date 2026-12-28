## Compiling the test files of a run together (issue #2361): the files of one folder are linked into one program
## (Linker.link_programs), which is checked and lowered once, and each file gets bytes of its own that hold what it has
## alone (Ir.Root). The bytes run as those of bdd_compile.agc do and differ only in the numbers of the tables. What
## does not fit a group is compiled alone, as every file was. Each link reads the files again, but a file whose text is
## the same is parsed once for the run (Modules.Parses).

import Front from "../analysis/front"
import Together from "../analysis/linked_group"
import Checker from "../check/checker"
import Problems from "../diagnostics/problem"
import Marks from "../aot/marks"
import Kernels from "../app/kernels"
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

## The files of a folder that are left for the caller to compile alone, and the trees after it, which they may take.
struct Grouped
  left: List[Missed]
  parses: Modules.Parses
end

## The files of each folder: the ones that `compile` takes together.
def folders(files: List[Missed], settings: Env.Settings) -> List[List[Missed]]
  found: Map[String, List[Missed]] = {}
  for file in files
    folder = Paths.directory_of(real_path(settings, file.path))
    found = found.put(folder, found.get(folder, []).push(file))
  end

  found.values
end

## Compiles the files of one folder that a group fits, with the trees of `before`, and hands the bytes of each to
## `done` with its `at`. A group only ever gives a program: any problem is left to the compile alone, which gives the
## diagnostic.
def compile(
  files: List[Missed],
  settings: Env.Settings,
  before: Modules.Parses,
  done: Fn[Int, Bytes, Result[Void]],
) -> Result[Grouped]
  written: Set[Int] = Set.new([])
  whole = link(files, settings, before.with(used: []))
  parses = whole.parses
  case whole.linked
    some(folder) ->
      for group in groups(folder)
        if group.roots.size == folder.linked.program.roots.size
          written = written.union(try compile_group(folder, group.roots, settings, done))
        elsif group.roots.size > 1
          # Linked again, so that the numbers of its modules (`@N::`) and nodes (Linker.id_ranges) do not count the
          # other files, and its bytes stay the same when one of those changes.
          again = link(group.roots.map do |root: String| folder.files[root] end, settings, parses)
          parses = again.parses
          case again.linked
            some(linked) if fitting(linked).size == group.roots.size ->
              written = written.union(try compile_group(linked, group.roots, settings, done))
            _ -> next
          end
        end
      end

    none -> written = written
  end

  left = files.select do |file: Missed| !written.include?(file.at) end
  ok(Grouped(left: left, parses: parses))
end

private

# A group holds at most SPREAD times the text that each of its files reaches, and SMALL bytes more: every file of the
# group has the tables of the whole of it, which its test process loads.
SPREAD = 2
SMALL = 16_384

# How many times a group is checked: the roots that reach a file with a problem are taken out for the next, and then
# those that reach a file with a call of a Native builtin.
PASSES = 3

# Files that linked together, each by the key of its module.
struct Linked
  files: Map[String, Missed]
  linked: Together.Group
end

# The files that linked (`none` when fewer than two did), and the trees after the link.
struct Link
  linked: Optional[Linked]
  parses: Modules.Parses
end

# The roots of a group, the keys of their modules and the size of the text of those.
struct Group
  roots: List[String]
  modules: Set[String]
  size: Int
end

# Links the files, with the trees of `parses`, and lets go of those that no link of the folder read: the first reads
# every file of the folder, so the trees of the folder before do not wait for its check. One file alone is not linked
# here, and the trees stay until it is compiled. Of two links to one file only one is here.
def link(files: List[Missed], settings: Env.Settings, parses: Modules.Parses) -> Link
  by_key: Map[String, Missed] = {}
  for file in files
    by_key = by_key.put(real_path(settings, file.path), file)
  end

  return Link(linked: none, parses: parses) if by_key.size < 2

  paths = by_key.values.map do |file: Missed| file.path end
  loaded = Modules.load_group(paths, settings, false, parses)
  linked = case Together.of(Linker.link_roots(loaded.roots, settings))
    some(group) -> some(Linked(files: by_key, linked: group))
    none -> none
  end

  Link(linked: linked, parses: Modules.used_parses(loaded.parses))
end

# The roots that may share a program: those with a `main` that reach no module that `apart?` keeps out, and whose
# modules were read as they are alone. A test file that another file imports was read as a test file or as a module,
# whichever came first, even when the importer then did not link.
def fitting(folder: Linked) -> List[String]
  folder.linked.program.roots.select do |root: String|
    (
      folder.linked.modules[root].declarations.any?(&main?) and
      folder.linked.reached[root].all? do |key: String|
        folder.linked.modules[key].tested == (key == root) and !apart?(folder.linked.modules[key])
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
  for key in folder.linked.modules.keys
    sizes = sizes.put(key, folder.linked.modules[key].text.bytesize)
  end

  whole: Map[String, Int] = {}
  roots = fitting(folder)
  for root in roots
    whole = whole.put(root, folder.linked.reached[root].map { |key: String| sizes[key] }.sum)
  end

  found: List[Group] = []
  largest_first = roots.sort_by do |root: String| -whole[root] end
  for root in largest_first
    keys = folder.linked.reached[root]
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
    linked = Together.slice(group.linked, left)
    case Front.check_linked(linked, settings)
      Front.Outcome.Rejected(problem) ->
        left = Together.without(group.linked, left, broken_files(linked, settings).add(problem.file))

      Front.Outcome.Done(front) ->
        case Lowering.lower_roots(linked, front.checked, group.linked.reached)
          Lowering.Lowered.Failed(_) -> return ok(Set.new([]))
          Lowering.Lowered.Done(program) ->
            marked = Kernels.marked(program, Marks.of(front.checked))
            alone = native_files(program).union(built_alone(program, marked, settings))
            return write(group, program, marked, settings, done) if alone.empty?

            left = Together.without(group.linked, left, alone)
        end
    end
  end

  ok(Set.new([]))
end

# The files with a function that calls a Native builtin. The table of the builtins is one for the whole group, and
# --deny-native refuses a program for a name in it (vm/loader.c).
def native_files(program: Ir.Program) -> Set[String]
  calling = program.functions.select do |function: Ir.Function| function.body.any?(&native?) end
  Set.new(calling.map do |function: Ir.Function| program.sources[function.file].file end)
end

# The files that are compiled alone to build their C, as a library is of the bytecode of one program.
def built_alone(program: Ir.Program, marked: List[Ir.Function], settings: Env.Settings) -> Set[String]
  case settings.aot
    Env.Aot.Build(_, _, _) -> Set.new(marked.map do |function: Ir.Function| program.sources[function.file].file end)
    _ -> Set.new([])
  end
end

def native?(instr: Ir.Instr) -> Bool = instr.op == "call-builtin" and instr.name.start_with?("Native.")

# The files with a problem in the body of a function, all found in one check.
def broken_files(linked: Linker.Linked, settings: Env.Settings) -> Set[String]
  case Checker.check_recovering(linked, settings)
    Checker.Recovering.Done(found) -> Set.new(found.problems.map do |problem: Problems.Problem| problem.file end)
    Checker.Recovering.Failed(problem) -> Set.new([problem.file])
  end
end

# Writes the file of each root that the lowering gave.
def write(
  group: Linked,
  program: Ir.Program,
  marked: List[Ir.Function],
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
            own = group.linked.reached[key].map do |name: String| group.linked.modules[name] end
            kernels = BytecodeCache.Kernels.Unmarked
            # With no C to build, a file that reaches a marked function is written here, and its entry says so.
            files = Set.new(own.map do |module: Linker.LinkedModule| module.file end)
            reached = marked.select do |function: Ir.Function| files.include?(program.sources[function.file].file) end
            if reached.size > 0
              kernels = Kernels.not_built(program, reached, group.files[key].path, settings)
            end

            BytecodeStore.store(group.files[key].plan, settings, own, bytes, kernels)
            try done.call(group.files[key].at, bytes)
            written = written.add(group.files[key].at)
        end
      end
  end

  ok(written)
end

def real_path(settings: Env.Settings, path: String) -> String = settings.workspace.real_path.call(path).unwrap_or(path)
