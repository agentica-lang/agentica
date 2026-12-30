## The files that the caches of the front end keep in `_build/` (the bytecode cache of `agentica FILE.agc`,
## io/bytecode_cache.agc, and the check cache, io/check_cache.agc): where the folder is, what an entry must match
## besides its own inputs, and the checks that make a folder and a file safe to trust. A cache entry is used only when
## it is what this program made, and any doubt is a miss (the rules are in the module doc of bytecode_cache.agc). This
## is front-end I/O, so the --deny-* flags (which are for the program) do not reach it.

import Paths from "../modules/import_path"
import Env from "../modules/link_env"
import Workspace from "../modules/workspace"
import Lock from "../packages/lock"
import Project from "../packages/project"
import RandomName from "random_name"
import SaveFile from "save_file"

# The deadline of each system call, in milliseconds, and the most one File.read_bytes gives.
IO_TIMEOUT_MS = 10_000
PIECE = 1_048_576

# A file that a run could not finish is left with this in its name; the next one to write removes the old ones.
TEMP_MARK = ".agcb.tmp-"
# The most that is read of an entry of one source file: as large as a program that the VM takes.
MAX_ENTRY_BYTES = 268_435_456
# How long a file of a cache stays that nothing used: thirty days.
UNUSED_SECONDS = 2_592_000
# The start of the name of a temporary folder of a native build or a prebuilt download.
FOLDER_MARK = ".tmp-"

## The file of a native cache entry that holds the SHA-256 of its library, and the answers of entry_problem.
RECEIPT = "receipt"
ENTRY_NOT_PRIVATE = "not private"
ENTRY_NOT_RECEIPT = "not its receipt"

## Where the caches of a root file are kept and what their entries must match. `build` is the `_build/` folder and
## `beside` is true for the `_build/` of the project, false for the folder of AGENTICA_BUILD_DIR. `libs_dir` is the
## folder whose agc_libs/ the build reads first. `binary` and `inputs` are lines of the key of an entry: the size, time
## and path of the running binary, and a digest of what, besides the files an import reads, changes what a build makes
## of the root.
struct Site
  build: String
  beside: Bool
  libs_dir: String
  binary: String
  inputs: String
end

## A folder of `_build/` that a cache writes in one run. It is made and swept once (`ready?`), and what that said is in
## `state`: a folder that did not take one file is not asked for the next.
struct Shelf
  build: String
  folder: String
  beside: Bool
  state: ATS[String, Bool]
end

## The site of the caches for the real path `real` of a root file. The inputs are read now, before the work, so a file
## that changes while the front end works makes the next lookup miss instead of keeping the old result under the new
## key.
def site(settings: Env.Settings, real: String) -> Result[Site]
  build = try File.stat(settings.self_path, IO_TIMEOUT_MS)
  root_dir = Paths.directory_of(real)
  project = try Project.find(settings.workspace, root_dir, settings.version)
  inputs = try inputs_digest(settings, project)
  libs_dir = Project.library_dir(project, root_dir)
  override = System.env(BUILD_VARIABLE)
  build_dir = Paths.join(libs_dir, BUILD_FOLDER)
  beside = true
  if override.ok? and override.unwrap! != ""
    build_dir = override.unwrap!
    beside = false
  end

  ok(
    Site(
      build: build_dir,
      beside: beside,
      libs_dir: libs_dir,
      binary: "build #{build.size_bytes}-#{build.modified_seconds} #{settings.self_path}",
      inputs: "inputs #{inputs}",
    ),
  )
end

# The folder or the file at `path` must be of this `kind` as it stands (File.lstat: a link is its own kind and is
# refused) and, where the system has owners and modes (`user` is not -1), be owned by the user of this process and
# writable by no one else. On Windows any real folder and file pass: the cache trusts its folder, with no owner or ACL
# check, and a folder that other users can write is out of scope.
def private_kind(path: String, kind: String, user: Int) -> Result[Void]
  info = try File.lstat(path, IO_TIMEOUT_MS)
  return error("#{path} is not a #{kind}") if info.kind != kind

  if user >= 0 and (info.user_id != user or info.mode.bit_and(GROUP_OTHER_WRITE) != 0)
    return error("#{path} is not private to this user")
  end

  ok()
end

## Why the native library `library` of the package cache entry `entry` (io/native_build.agc, io/native_prebuilt.agc)
## may not be loaded, or "": ENTRY_NOT_PRIVATE when the entry is not a folder private to `user` or the library is not
## a regular file (a link is refused; `private_library` also wants the file private), ENTRY_NOT_RECEIPT when the
## `receipt` of the entry does not hold the SHA-256 of the library: `digest` in hex when the caller has checked the
## bytes against it already, else "" to read the library.
def entry_problem(entry: String, library: String, user: Int, private_library: Bool, digest: String) -> String
  return ENTRY_NOT_PRIVATE if !private_kind(entry, "directory", user).ok?

  info = File.lstat(library, IO_TIMEOUT_MS)
  if !info.ok? or info.unwrap!.kind != "file" or (private_library and !private_kind(library, "file", user).ok?)
    return ENTRY_NOT_PRIVATE
  end

  wanted = digest
  if wanted == ""
    read = File.sha256(library, IO_TIMEOUT_MS)
    return ENTRY_NOT_RECEIPT if !read.ok?

    wanted = OpenSSL.Digest.hexencode(read.unwrap!)
  end

  receipt = File.read_text(Paths.join(entry, RECEIPT), IO_TIMEOUT_MS)
  return ENTRY_NOT_RECEIPT if !receipt.ok? or receipt.unwrap!.strip != wanted

  ""
end

# The user id of this process, which no builtin gives: the owner of a file made now with `create_private`, in the first
# temporary folder that takes one. The name is random and the file is new and not followed, so a planted name or link
# cannot give another id; a temporary folder that others can write without the sticky bit could still swap the file
# between the create and the stat, which is a setting of the user's. -1 on Windows, where `user_id` is always 0 and
# means nothing.
def own_user() -> Result[Int]
  return ok(-1) if System.os() == "windows"

  name = try RandomName.hex()
  places = ["/var/tmp", "/tmp"]
  from_environment = System.env("TMPDIR")
  if from_environment.ok? and from_environment.unwrap! != ""
    places = [from_environment.unwrap!].concat(places)
  end

  for place in places
    made_at = Paths.join(place, "agentica-id-#{name}")
    made = File.open(made_at, "create_private", IO_TIMEOUT_MS)
    if made.ok?
      _ = File.close(made.unwrap!, IO_TIMEOUT_MS)
      info = File.lstat(made_at, IO_TIMEOUT_MS)
      _ = Path.remove(made_at, IO_TIMEOUT_MS)
      return ok(info.unwrap!.user_id) if info.ok?
    end
  end

  error("cannot find out the user of this process")
end

## A shelf that nothing looked at yet.
def shelf(build: String, folder: String, beside: Bool) -> Shelf
  Shelf(build: build, folder: folder, beside: beside, state: ATS.new())
end

## Whether the run may write in the shelf. Both folders must be ones this program may trust, or be made now. The
## .gitignore goes in `_build/` when the cache makes it there.
def ready?(shelf: Shelf) -> Bool
  known = ATS.get(shelf.state, READY)
  return known.unwrap! if known.ok?

  ready = prepare(shelf).ok?
  if ready
    sweep(shelf.folder)
  end

  ATS.put(shelf.state, READY, ready)
  ready
end

## Replaces the file `name` of the shelf. False when it could not; the old file then stays, or none is left.
def put(shelf: Shelf, name: String, data: Bytes) -> Bool
  return false if !ready?(shelf)

  suffix = RandomName.hex()
  return false if !suffix.ok?

  temporary = Paths.join(shelf.folder, "#{suffix.unwrap!}#{TEMP_MARK}")
  if !write_private(temporary, data).ok?
    discard(temporary)
    ATS.put(shelf.state, READY, false)
    return false
  end

  install(temporary, Paths.join(shelf.folder, name))
end

# A folder that exists must pass private_kind; one that does not is made with `Dir.mkdir_private`, one level only (the
# folders above it are made with the default mode when they are missing). True when it was made now. A folder that
# another run made between the check and the mkdir is one that exists.
def private_folder(path: String, user: Int) -> Result[Bool]
  if File.lstat(path, IO_TIMEOUT_MS).ok?
    try private_kind(path, "directory", user)
    return ok(false)
  end

  above = Paths.directory_of(path)
  if above != ""
    _ = Dir.mkdir(above, IO_TIMEOUT_MS)
  end

  made = Dir.mkdir_private(path, IO_TIMEOUT_MS)
  if !made.ok?
    return error(made.message) if !File.lstat(path, IO_TIMEOUT_MS).ok?

    try private_kind(path, "directory", user)
    return ok(false)
  end

  ok(true)
end

# A new file that only this user can use. `create_private` fails on a name that exists and never follows a link.
def write_private(path: String, data: Bytes) -> Result[Void]
  out = try File.open(path, "create_private", IO_TIMEOUT_MS)
  written = SaveFile.write_all(out, data, IO_TIMEOUT_MS)
  closed = File.close(out, IO_TIMEOUT_MS)
  return written if !written.ok?

  closed
end

# Puts the new private file `temporary` (beside the target, named with TEMP_MARK) at `target`. A rename never replaces
# (Path.rename), so the old entry is removed first: a reader that comes in between finds none, which is a miss, and a
# run that dies in between leaves no entry. False when anything fails, and then `temporary` is removed: a run that lost
# the race to another one (its rename finds the entry the other made) must not leave its file. The write handle is
# closed by then (write_private closes it on every path).
def install(temporary: String, target: String) -> Bool
  remove_file(target)
  return true if rename_into_place(temporary, target)

  discard(temporary)
  false
end

# Removes a temporary file of this run. Only this run opens it, but on Windows a scanner (an antivirus or an indexer)
# can hold a file just written or renamed for a moment, and the removal then fails with a sharing violation; there it
# is tried again a few times. Elsewhere it is tried once: a failure there is permanent. A scanner that shares the file
# for deletion lets the removal succeed; on a file system without POSIX delete the name then stays in the folder until
# it lets go, which no retry shortens. A file that cannot be removed is left for the sweep.
def discard(path: String) -> Void
  tries = busy_tries()
  for attempt in 0...tries
    return if Path.remove(path, IO_TIMEOUT_MS).ok?

    if attempt + 1 < tries
      Task.sleep(BUSY_PAUSE_MS)
    end
  end
end

# Removes the file, link, FIFO, socket or device at `path` (a link is removed as a link, never followed). A folder in
# its place stays (the rename then fails and the entry is not written): `Path.remove` would delete the whole folder.
def remove_file(path: String) -> Void
  info = File.lstat(path, IO_TIMEOUT_MS)
  if info.ok? and info.unwrap!.kind != "directory"
    _ = Path.remove(path, IO_TIMEOUT_MS)
  end
end

# Removes the temporary files that a run left (it died between the write and the rename) once they are an hour old.
def sweep(folder: String) -> Void
  names = Dir.list(folder, IO_TIMEOUT_MS)
  return if !names.ok?

  sweep_older(folder, names.unwrap!.select { |name: String| name.include?(TEMP_MARK) }, STALE_TEMP_SECONDS)
end

## Removes the files `names` of `folder` that were written more than `seconds` ago.
def sweep_older(folder: String, names: List[String], seconds: Int) -> Void
  now = Time.now_ms() / 1000
  for name in names
    path = Paths.join(folder, name)
    info = File.lstat(path, IO_TIMEOUT_MS)
    if info.ok? and info.unwrap!.kind == "file" and now - info.unwrap!.modified_seconds > seconds
      _ = Path.remove(path, IO_TIMEOUT_MS)
    end
  end
end

# Removes the temporary folders (named `.tmp-...`) in `base` of builds or downloads that died, once they are an hour
# old. A native build or a prebuilt download is bounded well below that (ten and five minutes), so only a run suspended
# for over an hour in the middle of one (SIGSTOP, a sleeping laptop) can lose its folder here; its rename then fails
# and the entry is PKG-NATIVE-BUILD, never half made.
def sweep_folders(base: String) -> Void
  names = Dir.list(base, IO_TIMEOUT_MS)
  return if !names.ok?

  now = Time.now_ms() / 1000
  for name in names.unwrap!
    if name.start_with?(FOLDER_MARK)
      path = Paths.join(base, name)
      info = File.lstat(path, IO_TIMEOUT_MS)
      if info.ok? and info.unwrap!.kind == "directory" and now - info.unwrap!.modified_seconds > STALE_TEMP_SECONDS
        _ = Path.remove(path, IO_TIMEOUT_MS)
      end
    end
  end
end

## Marks the entry of a cache as used now: a file that goes and comes moves the time of its folder.
def used(entry: String) -> Void
  mark = Paths.join(entry, "used")
  remove_file(mark)
  _ = write_private(mark, "".bytes)
end

## Removes the entries of the cache `base`, with their lock files, that were neither made nor used for UNUSED_SECONDS.
def sweep_unused(base: String) -> Void
  names = Dir.list(base, IO_TIMEOUT_MS)
  return if !names.ok?

  now = Time.now_ms() / 1000
  for name in names.unwrap!
    path = Paths.join(base, name)
    info = File.lstat(path, IO_TIMEOUT_MS)
    next if !info.ok? or info.unwrap!.kind != "directory"

    if now - info.unwrap!.modified_seconds > UNUSED_SECONDS
      _ = Path.remove(path, IO_TIMEOUT_MS)
      remove_file("#{path}.lock")
    end
  end
end

def digest(data: Bytes) -> String = OpenSSL.Digest.sha256_hexdigest(data)

## The words of CC, else the system's compiler: the command a native build runs (io/native_build.agc).
def compiler_words(system: String) -> List[String]
  set = System.env("CC")
  if set.ok?
    words = set.unwrap!.split(" ").filter do |word: String| word != "" end
    return words if words.size > 0
  end

  return ["gcc"] if system == "windows"

  ["cc"]
end

## What a native build depends on besides its sources, as one line: a digest of the compiler's search variables (CC,
## CPATH and the others of io/native_build.agc) and of the file the compiler is (`compiler_path`). Only the entry of a
## program that has a native module holds it, so a start of any other program does not search PATH.
def compiler_line(system: String) -> String
  parts: List[String] = []
  for name in COMPILER_VARIABLES
    value = System.env(name)
    if value.ok?
      parts = parts.push("#{name} #{value.unwrap!}")
    end
  end

  "compiler #{digest(parts.push(compiler_path(system)).join("\n").bytes)}"
end

## The C compiler a native build would start, found as Process.spawn finds a command (`resolve` in vm/process.c): a
## name with a folder is that file, a bare name the first file of that name in a non-empty PATH entry, and on Windows
## only NAME.exe or NAME.com runs. The key holds every match of PATH as "CANDIDATE REAL", so a venv with no compiler
## keeps the cache and a wrapper such as ccache misses when the next match changes.
def compiler_path(system: String) -> String
  name = compiler_words(system)[0]
  windows = system == "windows"
  return "" if windows and !windows_name?(name)
  return runnable(name, windows) if has_folder?(name, windows)

  path = System.env("PATH")
  return "" if !path.ok?

  found = path_entries(path.unwrap!, windows).map { |folder| runnable("#{folder}/#{name}", windows) }
  found.select { |match| match != "" }.join(" ")
end

private

# The key of Shelf.state.
READY = "ready"

# The folder of the project (or of the root file) that holds the build outputs, and the variable that names another
# folder in place of the first.
BUILD_FOLDER = "_build"
BUILD_VARIABLE = "AGENTICA_BUILD_DIR"

# The variables that change what the build of a native module makes (io/native_build.agc).
COMPILER_VARIABLES = ["CC", "CPATH", "C_INCLUDE_PATH", "CPLUS_INCLUDE_PATH", "LIBRARY_PATH"]

LETTERS = "abcdefghijklmnopqrstuvwxyz"

# The files that decide which package or library an import reads, next to the manifest.
MANIFEST_FILE = "agentica.toml"
PROJECT_FILES = [MANIFEST_FILE, "agentica.lock"]

# The write bits of the group and of others (020 and 002).
GROUP_OTHER_WRITE = 18

STALE_TEMP_SECONDS = 3600

# How often, and how far apart, a removal or a rename that Windows refuses for a moment is tried there.
BUSY_TRIES = 10
BUSY_PAUSE_MS = 30

def prepare(shelf: Shelf) -> Result[Void]
  user = try own_user()
  made = try private_folder(shelf.build, user)
  if made and shelf.beside
    _ = write_private(Paths.join(shelf.build, ".gitignore"), "*\n".bytes)
  end

  try private_folder(shelf.folder, user)
  ok()
end

def busy_tries() -> Int
  return BUSY_TRIES if System.os() == "windows"

  1
end

# On Windows a rename into a folder is refused while a removal by Agentica 0.50 or older holds that folder, and, on a
# file system without POSIX delete, while a removed `target` that a reader has open keeps its name; either can leave
# no entry. There it is tried again, until something that stays is at `target`. An old entry that could not be
# removed ends the tries too: it is stale, and the next run writes it again.
def rename_into_place(temporary: String, target: String) -> Bool
  tries = busy_tries()
  for attempt in 0...tries
    return true if Path.rename(temporary, target, IO_TIMEOUT_MS).ok?
    return false if attempt + 1 == tries or stays?(target)

    Task.sleep(BUSY_PAUSE_MS)
  end

  false
end

# Whether `path` is a folder, or a file that opens: a removed file that still has its name does not.
def stays?(path: String) -> Bool
  info = File.lstat(path, IO_TIMEOUT_MS)
  return true if info.ok? and info.unwrap!.kind == "directory"

  handle = File.open(path, "read", IO_TIMEOUT_MS)
  return false if !handle.ok?

  _ = File.close(handle.unwrap!, IO_TIMEOUT_MS)
  true
end

# What, besides the files an import reads, changes what a build makes of the root: the environment that places
# libraries and packages, and the project (the manifest the build finds and its lock). The C compiler is not here: it
# is a line of its own (`compiler_line`).
def inputs_digest(settings: Env.Settings, project: Project.Project) -> Result[String]
  workspace = settings.workspace
  env = settings.env
  parts = ["env #{env.agentica_path}|#{env.xdg_data_home}|#{env.xdg_cache_home}|#{env.home}|#{env.local_app_data}"]
  case project
    Project.Project.Bare -> parts = parts.push("project -")
    Project.Project.Declared(manifest) ->
      parts = parts.push("project #{manifest.dir}")
      for name in PROJECT_FILES
        parts = parts.push("#{name} #{file_digest(workspace, Paths.join(manifest.dir, name))}")
      end

      parts = parts.concat(workspace_parts(workspace, manifest))
  end

  ok(digest(parts.join("\n").bytes))
end

# The entries of PATH that Process.spawn searches: the non-empty ones, and on Windows without the quotes around one.
def path_entries(path: String, windows: Bool) -> List[String]
  entries = path.split(":")
  if windows
    entries = path.split(";").map { |entry| unquote(entry) }
  end

  entries.select { |entry| entry != "" }
end

def unquote(entry: String) -> String
  return entry if entry.length < 2 or !entry.start_with?("\"") or !entry.end_with?("\"")

  entry.slice(1, entry.length - 2)
end

# The file that a start of `path` runs, as "CANDIDATE REAL"; "" when there is none. Any file but a folder runs; on
# Windows a path that does not end in .exe or .com is tried with each, .exe first.
def runnable(path: String, windows: Bool) -> String
  candidates = [path]
  if windows and !runnable_suffix?(path)
    candidates = ["#{path}.exe", "#{path}.com"]
  end

  for candidate in candidates
    info = File.stat(candidate, IO_TIMEOUT_MS)
    if info.ok? and info.unwrap!.kind != "directory"
      real = Path.real(candidate)
      return "#{candidate} #{real.unwrap!}" if real.ok?
    end
  end

  ""
end

def runnable_suffix?(path: String) -> Bool
  lower = path.downcase
  lower.end_with?(".exe") or lower.end_with?(".com")
end

def has_folder?(name: String, windows: Bool) -> Bool
  return name.include?("/") or name.include?("\\") or name.include?(":") if windows

  name.include?("/")
end

# A command Process.spawn starts on Windows: no \\?\ or \\.\ prefix, a ":" only in a drive letter, a file name
# after the last separator, and no end in a dot, a space, .cmd or .bat.
def windows_name?(name: String) -> Bool
  size = name.length
  leading = separator?(name.at(0)) and size >= 4 and separator?(name.at(1)) and separator?(name.at(3))
  return false if leading and (name.at(2) == "?" or name.at(2) == ".")

  rest = name
  if size > 2 and name.at(1) == ":" and separator?(name.at(2)) and LETTERS.include?(name.at(0).downcase)
    rest = name.slice(2, size - 2)
  end

  last = name.at(size - 1)
  lower = name.downcase
  script = lower.end_with?(".cmd") or lower.end_with?(".bat")
  !rest.include?(":") and !separator?(last) and ![".", " "].include?(last) and !script
end

def separator?(char: String) -> Bool = char == "/" or char == "\\"

# The workspace of the project (packages/members.agc): the manifest that holds the table, and the manifest of each
# member the lock names, which decide the packages a build reads from the members' folders; the manifest of each `path`
# package likewise. The .agc files of a member or a path are sources of the entry like any other.
def workspace_parts(workspace: Workspace.Workspace, found: Project.Found) -> List[String]
  parts: List[String] = []
  if found.members.root != ""
    manifest = Paths.join(found.members.root, MANIFEST_FILE)
    parts = ["workspace #{found.members.root} #{file_digest(workspace, manifest)}"]
  end

  for locked in found.lock.packages
    if Lock.in_place?(locked)
      folder = Project.folder_of(found.dir, found.members, locked)
      parts = parts.push("member #{folder} #{file_digest(workspace, Paths.join(folder, MANIFEST_FILE))}")
    end
  end

  parts
end

# "-" for a file that is not there.
def file_digest(workspace: Workspace.Workspace, path: String) -> String
  read = workspace.read_bytes.call(path)
  return "-" if !read.ok?

  digest(read.unwrap!)
end
