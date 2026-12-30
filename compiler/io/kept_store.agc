## The entries of compiled modules (app/kept_build.agc) on disk: one file for each imported file of the programs of a
## project, beside the entries of whole programs in `_build/bytecode/`, with the folder and file rules of those
## (io/cache_files.agc). A file has the bytes of the entry as bytecode/module_entry.agc writes them: the key that they
## are for and their digest are in them, so any other file is a miss and is written again.
##
## The key starts with a digest of the head of the check cache (io/check_cache.agc: the front end that is running, the
## binary, the inputs of the project, the C compiler), so a program never has code of two compilers.
##
## Nothing here fails a run: what cannot be read is a miss, and what cannot be written is compiled again.

import CheckCache from "../modules/check_cache"
import Paths from "../modules/import_path"
import Env from "../modules/link_env"
import CacheFiles from "cache_files"
import Checked from "check_cache"

## The entries of the project of one root file. `checked` is its check cache, which vouches for the files, and `names`
## the entries that there were at the start.
struct Store
  shelf: CacheFiles.Shelf
  checked: Checked.Plan
  compiler: String
  names: Set[String]
end

## The store for the root file `root`, or an error when a run may not keep entries. A folder that is missing has none,
## and the first write makes it.
def open(settings: Env.Settings, root: String) -> Result[Store]
  checked = try Checked.plan(settings, root, true)
  site = checked.site
  shelf = CacheFiles.shelf(site.build, Paths.join(site.build, FOLDER), site.beside)
  names: List[String] = []
  if try Checked.present?(site.build, shelf.folder, checked.user)
    names = try Dir.list(shelf.folder, CacheFiles.IO_TIMEOUT_MS)
  end

  ok(Store(shelf: shelf, checked: checked, compiler: CacheFiles.digest(checked.head.bytes), names: Set.new(names)))
end

## Whether there was a file for the entry of the source file `key`.
def has?(store: Store, key: String) -> Bool = store.names.include?(name_of(store, key))

def read(store: Store, settings: Env.Settings, key: String) -> Result[Bytes]
  path = Paths.join(store.shelf.folder, name_of(store, key))
  try CacheFiles.private_kind(path, "file", store.checked.user)
  settings.workspace.read_prefix.call(path, CacheFiles.MAX_ENTRY_BYTES)
end

## Keeps the entries that a compile made, and removes those that were written over thirty days ago and are of no file
## of this program (`used`): a file that is gone, a project that moved, or another program, which then compiles it
## again.
def keep(store: Store, entries: Map[String, Bytes], used: List[String]) -> Void
  return if entries.empty?

  for key in entries.keys
    CacheFiles.put(store.shelf, name_of(store, key), entries[key])
  end

  kept = Set.new(used.map { |key: String| name_of(store, key) })
  unused = store.names.to_a.select { |name: String| name.end_with?(ENTRY_END) and !kept.include?(name) }
  CacheFiles.sweep_older(store.shelf.folder, unused, CacheFiles.UNUSED_SECONDS)
end

## Removes the entries of the files `keys`, those of the check cache too: one of them made a compile fail.
def drop(store: Store, keys: List[String]) -> Void
  for key in keys
    CacheFiles.remove_file(Paths.join(store.shelf.folder, name_of(store, key)))
  end

  Checked.forget(store.checked, keys)
end

private

# The folder of the entries, in the build folder: that of the whole programs (io/bytecode_cache.agc).
FOLDER = "bytecode"
ENTRY_END = ".mod"
NAME_CHARS = 32

# The folder of the project is in the name and not what its manifest says, so an edit of the manifest replaces the
# entries.
def name_of(store: Store, key: String) -> String
  digest = CacheFiles.digest((CheckCache.piece(store.checked.site.libs_dir) + key).bytes)
  digest.slice(0, NAME_CHARS) + ENTRY_END
end
