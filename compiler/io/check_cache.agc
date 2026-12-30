## The check cache of `agentica check` and `agentica type-at` (issue #630) on disk: the entries of checked modules
## (modules/check_cache.agc says what an entry holds and when the core may use it) kept in `_build/check/`, with the
## folder, `AGENTICA_BUILD_DIR` and `--no-cache` rules of the bytecode cache (io/bytecode_cache.agc).
##
## There is one file for each source file of the programs checked (a path, or a `std/` name), named by a digest of its
## key, so the folder holds at most one entry for each file and an edit replaces the old entry. A file is a head with
## the key of the run (the format, the version, the size, time and path of the binary, its front end, the digest of the
## project inputs, as the bytecode cache has them, and the line of the C compiler) and then the text of the entry. A
## read compares the head, so an entry made by another build or for another project is a miss. The entry says which
## text it is for and the core compares that with the text it read, so the cache is never asked which file changed: a
## changed file is read in full, and a file that is the same is not parsed and checked again.
##
## An entry can make `check` skip the function bodies of a module, so the folder and every entry pass the private
## checks of io/cache_files.agc, as for the bytecode cache. An entry is untrusted data:
## the core validates what it reads, and a corrupt one is a miss. Anything that fails turns the cache off for the run,
## or makes one entry a miss; nothing here fails a run.

import Paths from "../modules/import_path"
import Env from "../modules/link_env"
import CheckCache from "../modules/check_cache"
import Workspace from "../modules/workspace"
import CacheFiles from "cache_files"

## Where the entries of one run are, what their head must say, and whether the folder exists and may be trusted now
## (`present`; a folder that is missing is made by the first write).
struct Plan
  site: CacheFiles.Site
  shelf: CacheFiles.Shelf
  head: String
  user: Int
  present: Bool
end

## `settings` with the check cache of the project of the root file `root` in its Workspace, or `settings` as they are
## when there is no cache to use: `wanted` is false for `--no-cache`, the front end was not started by the binary or
## reads a stdlib/ folder, or the folder is not one that can be trusted.
def attach(settings: Env.Settings, root: String, wanted: Bool) -> Env.Settings
  planned = plan(settings, root, wanted)
  return settings if !planned.ok?

  using(settings, planned.unwrap!)
end

## `settings` with the check cache of `plan`.
def using(settings: Env.Settings, plan: Plan) -> Env.Settings
  settings.with(workspace: settings.workspace.with(check_cache: port(plan)))
end

## Removes the entries for the files `keys`.
def forget(plan: Plan, keys: List[String]) -> Void
  for key in keys
    CacheFiles.remove_file(Paths.join(plan.shelf.folder, entry_name(plan, key)))
  end
end

## `settings` with a check cache that keeps no entry for `file`, whose text is a buffer (`check --stdin`): the entry it
## has is for the text of the disk.
def sparing(settings: Env.Settings, file: String) -> Env.Settings
  workspace = settings.workspace
  cache = workspace.check_cache
  spared = workspace.real_path.call(file).unwrap_or(file)
  settings.with(
    workspace: workspace.with(
      check_cache: cache.with(write: ->(key, text) { key != spared and cache.write.call(key, text) }),
    ),
  )
end

## The plan for the root file `root` (as typed).
def plan(settings: Env.Settings, root: String, wanted: Bool) -> Result[Plan]
  return error("the cache is off") if !wanted or settings.self_path == ""

  case settings.std
    Env.StdProvider.Folder(_) -> error("the front end reads a stdlib folder")
    Env.StdProvider.Embedded -> planned(settings, root)
  end
end

private

# The folder of the entries, in the build folder.
CHECK_FOLDER = "check"

# The first line of the head of an entry; change it when the layout of a file changes.
FORMAT = "agentica-check-cache-2"

# The source of the binary that is a digest of its front end (vm/tools/gen-embedded.sh). The size and the time of the
# binary do not tell two builds apart when a copy keeps the time.
FRONT_END = "internal/front_end"

# The characters of the digest in the name of an entry, and its ending.
NAME_CHARS = 32
ENTRY_END = ".chk"

# The plan of a front end that is the binary's: the site of the project, the user of the process and the state of the
# folders. A root that cannot be resolved, or has a line feed in its path, has no plan.
def planned(settings: Env.Settings, root: String) -> Result[Plan]
  real = try settings.workspace.real_path.call(root)
  return error("the path has a line feed") if real.include?("\n")

  site = try CacheFiles.site(settings, real)
  user = try CacheFiles.own_user()
  folder = Paths.join(site.build, CHECK_FOLDER)
  present = try folders_present(site.build, folder, user)
  compiler = CacheFiles.compiler_line(settings.env.os)
  front_end = try settings.workspace.std_source.call(FRONT_END)
  parts = [FORMAT, "version #{settings.version}", site.binary, "front end #{front_end}", site.inputs, compiler]
  ok(
    Plan(
      site: site,
      shelf: CacheFiles.shelf(site.build, folder, site.beside),
      head: parts.join("\n"),
      user: user,
      present: present,
    ),
  )
end

# Whether the folders exist and are private (a folder that is there and is not private is an error: the cache is off),
# false when `check/` is missing, which a write makes.
def folders_present(build: String, folder: String, user: Int) -> Result[Bool]
  if !File.lstat(build, CacheFiles.IO_TIMEOUT_MS).ok? or !File.lstat(folder, CacheFiles.IO_TIMEOUT_MS).ok?
    return ok(false)
  end

  try CacheFiles.private_kind(build, "directory", user)
  try CacheFiles.private_kind(folder, "directory", user)
  ok(true)
end

# The check cache a Workspace holds: reads and writes of the entries of `plan`. A block is a function value only as the
# block of a call, so the helpers below hand it back.
def port(plan: Plan) -> Workspace.CheckCache
  Workspace.CheckCache(
    on: true,
    read: ->(key) { read_entry(plan, key) },
    write: ->(key, text) { write_entry(plan, key, text) },
  )
end

# The name of the entry for the file `key`. It holds the project inputs too, so two projects that share a build folder
# (AGENTICA_BUILD_DIR) do not replace each other's entries for a file they both import.
def entry_name(plan: Plan, key: String) -> String
  name = CacheFiles.digest((CheckCache.piece(plan.site.inputs) + key).bytes).slice(0, NAME_CHARS)
  "#{name}#{ENTRY_END}"
end

# The text of the entry for `key` when the file is a regular file of this user that no one else can write, was made
# for this run (the head) and File.read_text takes it (it stops at 1 MiB: the entry of a larger file is a miss).
def read_entry(plan: Plan, key: String) -> Result[String]
  return error("there is no entry") if !plan.present

  path = Paths.join(plan.shelf.folder, entry_name(plan, key))
  try CacheFiles.private_kind(path, "file", plan.user)
  text = try File.read_text(path, CacheFiles.IO_TIMEOUT_MS)
  wanted = "#{plan.head}\n"
  return error("the entry is for another build or project") if !text.start_with?(wanted)

  ok(text.slice(wanted.length, text.length - wanted.length))
end

# Replaces the entry for `key`. False when anything fails.
def write_entry(plan: Plan, key: String, text: String) -> Bool
  CacheFiles.put(plan.shelf, entry_name(plan, key), "#{plan.head}\n#{text}".bytes)
end
